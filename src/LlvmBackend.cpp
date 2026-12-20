#include "jaco/LlvmBackend.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <vector>

#ifdef JACO_ENABLE_LLVM

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include "jaco/ExternSignature.hpp"

namespace Jaco {

namespace {

using namespace llvm;

// Value shapes tracked for the stack slots. Everything lives in i64 slots;
// floats are doubles stored as i64 bits. StringArray is a [count][capacity]
// array of string pointers (main's argv / envp). Class is a compile-time
// token for a class value, Object an instance pointer and Method a bound
// method (the slot keeps the receiver); Meta::class_name carries the class
// (or "Point[]" for an array with known element class) and Meta::method_name
// the method of a Method value.
enum class Kind { Int, Float, String, StringArray, Bool, Null, Class, Object, Method, Array, Box };

struct Meta {
    Kind kind = Kind::Int;
    bool unsigned_value = false;
    bool is_constant = false;
    long long constant_value = 0;
    // the slot may hold any kind at run time (an `any` parameter or a
    // generic `T`), so kind-dependent decisions must be rejected
    bool dynamic = false;
    std::string class_name;
    std::string method_name;
    // for a closure value created here: the proto it runs, so the call
    // result gets the right shape
    int closure_proto = -1;
    // for a pointer value: the shape of what it points at (a slot)
    Kind pointee_kind = Kind::Int;
    std::string pointee_class;
    bool pointee_known = false;
};

// What a slot stores: adopt the incoming shape unless the two disagree, in
// which case the slot is only known to be an integer.
void merge_meta(Meta& stored, const Meta& incoming) {
    bool was_dynamic = stored.dynamic;
    if (stored.kind == Kind::Int && stored.class_name.empty()) {
        stored.kind = incoming.kind;
        stored.unsigned_value = incoming.unsigned_value;
        stored.class_name = incoming.class_name;
        stored.method_name = incoming.method_name;
        stored.closure_proto = incoming.closure_proto;
        stored.pointee_kind = incoming.pointee_kind;
        stored.pointee_class = incoming.pointee_class;
        stored.pointee_known = incoming.pointee_known;
    } else if ((stored.kind == Kind::Null && incoming.kind == Kind::Box) ||
               (stored.kind == Kind::Box && incoming.kind == Kind::Null)) {
        // null is representable in a boxed slot (a null box is the 0 pointer)
        stored = stored.kind == Kind::Box ? stored : incoming;
    } else if (stored.kind == Kind::Box && incoming.kind == Kind::Box &&
               stored.method_name == incoming.method_name) {
        // any two plain boxes agree; the closure proto is only known when
        // both sides know the same one
        if (stored.closure_proto != incoming.closure_proto) {
            stored.closure_proto = -1;
        }
        stored.class_name.clear();
    } else if (stored.kind == Kind::Array && incoming.kind == Kind::Array) {
        // an unknown element class does not erase a known one; only two
        // different known classes make the element shape unknown
        if (stored.class_name.empty()) {
            stored.class_name = incoming.class_name;
        } else if (!incoming.class_name.empty() &&
                   stored.class_name != incoming.class_name) {
            stored.class_name.clear();
        }
    } else if (stored.kind != incoming.kind || stored.class_name != incoming.class_name ||
               stored.method_name != incoming.method_name ||
               stored.closure_proto != incoming.closure_proto) {
        stored = Meta{};
    } else if (stored.unsigned_value != incoming.unsigned_value) {
        stored.unsigned_value = false;
    } else if (stored.pointee_known && incoming.pointee_known &&
               (stored.pointee_kind != incoming.pointee_kind ||
                stored.pointee_class != incoming.pointee_class)) {
        stored.pointee_known = false;
    }
    stored.dynamic = was_dynamic || incoming.dynamic;
}

// Array element markers kept in Meta::class_name: an object array is
// "Class[]", an `any` pack is "<any>", and arrays of primitives use these
// tags so indexing knows the element shape (an empty class means a raw i64).
const char* const kStringElement = "<string>";
const char* const kFloatElement = "<float>";
const char* const kBoolElement = "<bool>";

// the shape of one element of an array with the given element marker
Meta array_element_meta(const std::string& element_class) {
    Meta result;
    if (element_class == kStringElement) {
        result.kind = Kind::String;
    } else if (element_class == kFloatElement) {
        result.kind = Kind::Float;
    } else if (element_class == kBoolElement) {
        result.kind = Kind::Bool;
    } else if (element_class.size() > 2 &&
               element_class.compare(element_class.size() - 2, 2, "[]") == 0) {
        result.kind = Kind::Object;
        result.class_name = element_class.substr(0, element_class.size() - 2);
    }
    return result;
}

long long bits_of(double value) {
    long long bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    return bits;
}

// The value shape a declared Jaco type has in an i64 slot.
Kind kind_of_declared_type(const std::string& type) {
    std::string base = type.substr(0, type.find_first_of("<*[&"));
    if (type.find('*') != std::string::npos || type.find('[') != std::string::npos) {
        return Kind::Int;   // arrays and pointers are integer-sized slots
    }
    if (type.find('&') != std::string::npos) {
        return Kind::Int;   // a reference is the address of a slot
    }
    if (base == "string" || base == "char") {
        return Kind::String;
    }
    if (base == "f32" || base == "f64" || base == "f16") {
        return Kind::Float;
    }
    if (base == "bool") {
        return Kind::Bool;
    }
    if (base == "void" || base == "null" || base == "nullptr" || base == "nullref") {
        return Kind::Null;
    }
    return Kind::Int;
}

bool is_aggregate_type(const std::string& type) {
    return type.find('*') != std::string::npos || type.find('[') != std::string::npos;
}

std::string base_type_name(const std::string& type) {
    return type.substr(0, type.find_first_of("<*[&"));
}

std::string constant_text(const FunctionProto& proto, int index) {
    if (index < 0 || index >= static_cast<int>(proto.constants.size())) {
        return "";
    }
    return proto.constants[static_cast<size_t>(index)].string_value;
}

// find a relative path by walking up from the working directory
std::string resolve_existing(const std::string& relative,
                             const std::vector<std::string>& extra_directories = {}) {
    // the toolchain's own library directories come first
    for (const std::string& directory : extra_directories) {
        std::filesystem::path candidate = std::filesystem::path(directory) / relative;
        if (std::filesystem::is_regular_file(candidate)) {
            return candidate.string();
        }
    }
    std::filesystem::path current = std::filesystem::current_path();
    while (true) {
        std::filesystem::path candidate = current / relative;
        // a library is a file: a same-named directory must not be picked up
        if (std::filesystem::is_regular_file(candidate)) {
            return candidate.string();
        }
        if (!current.has_parent_path() || current.parent_path() == current) {
            break;
        }
        current = current.parent_path();
    }
    return "";
}

class Emitter {
public:
    bool emit(const Chunk& program, const std::string& path, std::string& error,
              NativeLinkInfo* link_info, const NativeOptions& options);

private:
    const Chunk* program_chunk = nullptr;
    int optimization_level = 2;
    NativeOptions native_options;
    // the MS x64 ABI passes structs of 8 bytes or less as integers and larger
    // ones by reference (LLVM's own aggregate lowering classifies them
    // differently, so the frontend has to coerce like clang does)
    bool microsoft_abi = false;
    LLVMContext context;
    std::unique_ptr<Module> module;
    std::map<std::string, int> function_indices;
    std::set<int> compiled;
    std::vector<int> queue;
    std::map<std::string, ExternSignature> extern_signatures;
    std::map<std::string, std::string> extern_symbols;
    std::map<std::string, Function*> extern_functions;
    std::vector<std::string> link_libraries;
    std::vector<std::string> runtime_libraries;
    Function* printf_function = nullptr;
    Function* pow_function = nullptr;
    Function* malloc_function = nullptr;
    Function* strlen_function = nullptr;
    Function* strcmp_function = nullptr;
    Function* snprintf_function = nullptr;
    Function* memcpy_function = nullptr;
    // one i64 slot per Jaco global variable (enum members included), written
    // by the module init function and shared by every compiled function
    std::map<std::string, GlobalVariable*> global_slots;
    std::map<std::string, Meta> global_meta;
    int global_symbol_count = 0;
    // methods: "Class::method" -> function proto index, from the module
    // init's Method instructions; field defaults are globals written by the
    // ClassField instructions
    std::map<std::string, int> method_protos;
    std::map<int, std::string> method_owners;
    std::map<std::string, GlobalVariable*> field_default_slots;
    // one uniform-signature forwarder per function used as a value
    std::map<int, Function*> function_thunks;
    // closures: a proto reached through OpCode::Closure from inside another
    // function takes the captured frame as a hidden last parameter, and every
    // function whose frame a closure captures keeps its locals in a heap block
    std::set<int> nested_protos;
    std::set<int> captured_frames;
    // the function a nested proto was created in (for captured slot shapes)
    std::map<int, int> closure_parents;
    // the final slot shapes of every compiled function, by proto index
    std::map<int, std::vector<Meta>> proto_slot_meta;
    // runtime class ids: a boxed object's tag names its class, and every
    // instance stores its own id so inherited overrides dispatch right
    std::map<std::string, int> class_ids;
    std::vector<std::string> class_names;

    // class metadata from the chunk: static layouts for the native object model
    const ClassInfo* find_class(const std::string& name) const;
    std::vector<std::string> class_layout(const std::string& name) const;
    int field_index(const std::string& class_name, const std::string& field) const;
    std::string field_declared_type(const std::string& class_name, const std::string& field) const;
    Meta meta_for_declared_type(const std::string& type) const;
    bool class_has_constructor(const std::string& name) const;
    bool class_matches(const std::string& actual, const std::string& target) const;
    std::string find_method_owner(const std::string& class_name, const std::string& method) const;
    GlobalVariable* default_slot(const std::string& key);
    int class_id_of(const std::string& name) const;
    Function* function_thunk(int proto_index);

    void collect_library(const std::string& library, const std::string& import_library);
    GlobalVariable* global_slot(const std::string& name);
    bool compile_function(int proto_index, std::string& error);
    Function* declare_extern(const std::string& name);
    Type* extern_type(const ExternType& type);
};

const ClassInfo* Emitter::find_class(const std::string& name) const {
    if (!program_chunk) {
        return nullptr;
    }
    for (const ClassInfo& klass : program_chunk->classes) {
        if (klass.name == name) {
            return &klass;
        }
    }
    // a short name matches the last segment of a qualified one
    for (const ClassInfo& klass : program_chunk->classes) {
        if (klass.name.size() > name.size() &&
            klass.name.compare(klass.name.size() - name.size(), name.size(), name) == 0 &&
            klass.name[klass.name.size() - name.size() - 1] == '.') {
            return &klass;
        }
    }
    return nullptr;
}

// ancestor fields first, then the class's own, each name once
std::vector<std::string> Emitter::class_layout(const std::string& name) const {
    std::vector<std::string> chain;
    std::string current = name;
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        const ClassInfo* klass = find_class(current);
        if (!klass) {
            break;
        }
        chain.push_back(klass->name);
        current = klass->parent;
    }
    std::vector<std::string> fields;
    for (auto entry = chain.rbegin(); entry != chain.rend(); ++entry) {
        const ClassInfo* klass = find_class(*entry);
        for (const std::string& field : klass->fields) {
            if (std::find(fields.begin(), fields.end(), field) == fields.end()) {
                fields.push_back(field);
            }
        }
    }
    return fields;
}

int Emitter::field_index(const std::string& class_name, const std::string& field) const {
    std::vector<std::string> layout = class_layout(class_name);
    for (size_t index = 0; index < layout.size(); index++) {
        if (layout[index] == field) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

std::string Emitter::field_declared_type(const std::string& class_name,
                                        const std::string& field) const {
    std::string current = class_name;
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        const ClassInfo* klass = find_class(current);
        if (!klass) {
            break;
        }
        for (size_t index = 0; index < klass->fields.size(); index++) {
            if (klass->fields[index] == field) {
                return index < klass->field_types.size() ? klass->field_types[index] : "";
            }
        }
        current = klass->parent;
    }
    return "";
}

Meta Emitter::meta_for_declared_type(const std::string& type) const {
    Meta result;
    // a reference slot holds the address of the caller's slot (`i64&`); a `&`
    // inside a function type or generic arguments is not a reference shape
    size_t ampersand = type.find('&');
    if (ampersand != std::string::npos && type.find('<') == std::string::npos &&
        type.compare(0, 3, "fn(") != 0) {
        Meta pointee = meta_for_declared_type(
            type.substr(0, ampersand) + type.substr(ampersand + 1));
        result.kind = Kind::Int;
        result.pointee_kind = pointee.kind;
        result.pointee_class = pointee.class_name;
        result.pointee_known = true;
        return result;
    }
    result.kind = kind_of_declared_type(type);
    std::string base = base_type_name(type);
    // `any` is a tagged box; `any[]` is the variadic pack of boxes
    if (base == "any") {
        result.dynamic = true;
        if (type.find('[') != std::string::npos) {
            result.kind = Kind::Array;
            result.class_name = "<any>";
        } else {
            result.kind = Kind::Box;
        }
        return result;
    }
    // a function type is a tagged box too (the tag names the function)
    if (type.compare(0, 3, "fn(") == 0) {
        result.kind = Kind::Box;
        result.dynamic = true;
        return result;
    }
    // an array of primitives remembers its element kind for indexing
    if (type.find('*') == std::string::npos && type.find('[') != std::string::npos) {
        if (base == "string" || base == "char") {
            result.class_name = kStringElement;
        } else if (base == "f32" || base == "f64" || base == "f16") {
            result.class_name = kFloatElement;
        } else if (base == "bool") {
            result.class_name = kBoolElement;
        }
    }
    // a bare generic parameter has no static kind
    if (base.size() == 1 && std::isupper(static_cast<unsigned char>(base[0]))) {
        result.dynamic = true;
    }
    const ClassInfo* klass = find_class(base);
    if (!klass) {
        return result;
    }
    if (!is_aggregate_type(type)) {
        result.kind = Kind::Object;
        result.class_name = klass->name;
    } else if (type.find('*') == std::string::npos) {
        result.class_name = klass->name + "[]";
    }
    return result;
}

bool Emitter::class_has_constructor(const std::string& name) const {
    const ClassInfo* klass = find_class(name);
    return klass && klass->has_constructor;
}

// true when `actual` is `target` or inherits from it
bool Emitter::class_matches(const std::string& actual, const std::string& target) const {
    std::string current = actual;
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        if (current == target) {
            return true;
        }
        const ClassInfo* klass = find_class(current);
        if (!klass) {
            break;
        }
        current = klass->parent;
    }
    return false;
}

Type* Emitter::extern_type(const ExternType& type) {
    using ExternKind = ExternType::Kind;
    switch (type.kind) {
        case ExternKind::Void: return Type::getVoidTy(context);
        case ExternKind::Bool: return Type::getInt8Ty(context);
        case ExternKind::Int: {
            int bits = std::min(std::max(type.bits, 8), 64);
            return Type::getIntNTy(context, static_cast<unsigned>(bits));
        }
        case ExternKind::Float:
            return type.bits == 32 ? Type::getFloatTy(context) : Type::getDoubleTy(context);
        case ExternKind::Pointer:
        case ExternKind::String: return PointerType::get(context, 0);
        case ExternKind::Struct: {
            // the C aggregate: one LLVM element per field, in layout order
            std::vector<Type*> elements;
            for (const auto& field : type.fields) {
                Type* element = extern_type(field.second);
                if (!element) {
                    return nullptr;
                }
                elements.push_back(element);
            }
            return StructType::get(context, elements);
        }
        default: return nullptr;
    }
}

Function* Emitter::declare_extern(const std::string& name) {
    auto found = extern_functions.find(name);
    if (found != extern_functions.end()) {
        return found->second;
    }
    auto signature = extern_signatures.find(name);
    if (signature == extern_signatures.end()) {
        return nullptr;
    }
    Type* i64_type = Type::getInt64Ty(context);
    Type* pointer_type = PointerType::get(context, 0);
    const ExternSignature& declared = signature->second;
    bool return_by_pointer = microsoft_abi &&
        declared.result.kind == ExternType::Kind::Struct && declared.result.size() > 8;
    std::vector<Type*> params;
    if (return_by_pointer) {
        params.push_back(pointer_type);
    }
    for (const ExternType& parameter : declared.params) {
        if (microsoft_abi && parameter.kind == ExternType::Kind::Struct) {
            // <= 8 bytes travels in one integer register, larger by reference
            params.push_back(parameter.size() > 8 ? pointer_type : i64_type);
            continue;
        }
        Type* type = extern_type(parameter);
        if (!type) {
            return nullptr;
        }
        params.push_back(type);
    }
    Type* result = nullptr;
    if (return_by_pointer) {
        result = Type::getVoidTy(context);
    } else if (microsoft_abi && declared.result.kind == ExternType::Kind::Struct) {
        result = i64_type;
    } else {
        result = extern_type(declared.result);
    }
    if (!result) {
        return nullptr;
    }
    FunctionType* type = FunctionType::get(result, params, declared.variadic);
    auto symbol = extern_symbols.find(name);
    std::string linkage_name = symbol == extern_symbols.end() || symbol->second.empty()
        ? name
        : symbol->second;
    if (Function* existing = module->getFunction(linkage_name)) {
        extern_functions[name] = existing;
        return existing;
    }
    Function* function = Function::Create(type, Function::ExternalLinkage, linkage_name, module.get());
    extern_functions[name] = function;
    return function;
}

// a Jaco global variable's storage; the symbol is sanitized and numbered so a
// global can never collide with a C symbol or another global
GlobalVariable* Emitter::global_slot(const std::string& name) {
    auto found = global_slots.find(name);
    if (found != global_slots.end()) {
        return found->second;
    }
    std::string symbol = "g_";
    for (char character : name) {
        symbol += (std::isalnum(static_cast<unsigned char>(character)) || character == '_' ||
                   character == '.')
            ? character
            : '_';
    }
    symbol += "_" + std::to_string(global_symbol_count++);
    Type* i64_type = Type::getInt64Ty(context);
    GlobalVariable* slot = new GlobalVariable(
        *module, i64_type, false, GlobalValue::InternalLinkage,
        ConstantInt::get(i64_type, 0), symbol);
    global_slots[name] = slot;
    return slot;
}

GlobalVariable* Emitter::default_slot(const std::string& key) {
    auto found = field_default_slots.find(key);
    if (found != field_default_slots.end()) {
        return found->second;
    }
    Type* i64_type = Type::getInt64Ty(context);
    GlobalVariable* slot = new GlobalVariable(
        *module, i64_type, false, GlobalValue::InternalLinkage,
        ConstantInt::get(i64_type, 0), "default_" + std::to_string(global_symbol_count++));
    field_default_slots[key] = slot;
    return slot;
}

std::string Emitter::find_method_owner(const std::string& class_name,
                                      const std::string& method) const {
    std::string current = class_name;
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        if (method_protos.count(current + "::" + method)) {
            return current;
        }
        const ClassInfo* klass = find_class(current);
        if (!klass) {
            break;
        }
        current = klass->parent;
    }
    return "";
}

int Emitter::class_id_of(const std::string& name) const {
    const ClassInfo* klass = find_class(name);
    if (!klass) {
        return -1;
    }
    auto found = class_ids.find(klass->name);
    return found == class_ids.end() ? -1 : found->second;
}

// A forwarder with one uniform signature - (i64 x 8, i64 argc, i64 frame) -> i64
// - so a function value can be called without knowing which function it is at
// compile time. The box stores this pointer (paired with the captured frame);
// the real function is called with its own signature here.
Function* Emitter::function_thunk(int proto_index) {
    auto found = function_thunks.find(proto_index);
    if (found != function_thunks.end()) {
        return found->second;
    }
    const FunctionProto& proto = *program_chunk->functions[static_cast<size_t>(proto_index)];
    if (proto.is_method || proto.variadic_index >= 0 || proto.params.size() > 8) {
        return nullptr;
    }
    bool nested = nested_protos.count(proto_index) > 0;
    Type* i64_type = Type::getInt64Ty(context);
    FunctionType* thunk_type = FunctionType::get(i64_type, std::vector<Type*>(10, i64_type), false);
    Function* thunk = Function::Create(thunk_type, Function::InternalLinkage,
                                      "thunk_" + std::to_string(proto_index), module.get());
    BasicBlock* block = BasicBlock::Create(context, "entry", thunk);
    IRBuilder<> builder(block);
    std::vector<Value*> call_args;
    auto argument = thunk->arg_begin();
    for (size_t index = 0; index < proto.params.size(); index++) {
        call_args.push_back(&*(argument + static_cast<long>(index)));
    }
    call_args.push_back(&*(argument + 8));   // argc
    if (nested) {
        call_args.push_back(&*(argument + 9));   // captured frame
    }
    queue.push_back(proto_index);
    Function* callee = module->getFunction("fn_" + std::to_string(proto_index));
    if (!callee) {
        return nullptr;
    }
    builder.CreateRet(builder.CreateCall(callee, call_args));
    function_thunks[proto_index] = thunk;
    return thunk;
}

void Emitter::collect_library(const std::string& library, const std::string& import_library) {
    std::string resolved_runtime = resolve_existing(library, native_options.library_directories);
    runtime_libraries.push_back(resolved_runtime.empty() ? library : resolved_runtime);
    if (!import_library.empty()) {
        std::string resolved_import =
            resolve_existing(import_library, native_options.library_directories);
        link_libraries.push_back(resolved_import.empty() ? import_library : resolved_import);
        return;
    }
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
        std::string resolved = resolve_existing(candidate, native_options.library_directories);
        if (!resolved.empty()) {
            link_libraries.push_back(resolved);
            break;
        }
    }
}

bool Emitter::emit(const Chunk& program, const std::string& path, std::string& error,
                   NativeLinkInfo* link_info, const NativeOptions& options) {
    program_chunk = &program;
    this->optimization_level = options.optimization_level;
    native_options = options;
    module = std::make_unique<Module>("jaco", context);
    const std::string triple_text = sys::getDefaultTargetTriple();
    const Triple triple(triple_text);
    microsoft_abi = triple.isOSWindows() && triple.getArch() == Triple::x86_64;
    for (const ClassInfo& klass : program.classes) {
        class_ids[klass.name] = static_cast<int>(class_names.size());
        class_names.push_back(klass.name);
    }
    const FunctionProto& entry = *program.functions[static_cast<size_t>(program.entry)];
    for (size_t index = 0; index + 1 < entry.code.size(); index++) {
        if (entry.code[index].op == OpCode::Closure && entry.code[index + 1].op == OpCode::DefineGlobal) {
            function_indices[constant_text(entry, entry.code[index + 1].operand)] =
                entry.code[index].operand;
        }
    }
    // methods are attached to classes in the init: GetGlobal <class>,
    // Closure <proto>, Method <name>
    {
        std::string last_class;
        int last_closure = -1;
        for (const Instruction& inst : entry.code) {
            if (inst.op == OpCode::GetGlobal) {
                const ClassInfo* klass = find_class(constant_text(entry, inst.operand));
                if (klass) {
                    last_class = klass->name;
                }
            } else if (inst.op == OpCode::Closure) {
                last_closure = inst.operand;
            } else if (inst.op == OpCode::Method) {
                if (!last_class.empty() && last_closure >= 0) {
                    method_protos[last_class + "::" + constant_text(entry, inst.operand)] =
                        last_closure;
                    method_owners[last_closure] = last_class;
                }
                last_closure = -1;
            }
        }
    }
    // a closure created inside a function captures that frame: the target
    // proto gets the frame as a hidden parameter, and the creator's frame moves
    // to the heap so the closure can outlive the call
    for (size_t index = 0; index < program.functions.size(); index++) {
        const FunctionProto& proto = *program.functions[index];
        if (static_cast<int>(index) == program.entry) {
            continue;
        }
        for (const Instruction& inst : proto.code) {
            if (inst.op != OpCode::Closure) {
                continue;
            }
            nested_protos.insert(inst.operand);
            captured_frames.insert(static_cast<int>(index));
            if (!closure_parents.count(inst.operand)) {
                closure_parents[inst.operand] = static_cast<int>(index);
            }
        }
    }
    for (size_t index = 0; index + 6 < entry.code.size(); index++) {
        if (entry.code[index].op != OpCode::GetGlobal ||
            constant_text(entry, entry.code[index].operand) != "__bind_extern") {
            continue;
        }
        size_t cursor = index + 1;
        if (entry.code[cursor].op != OpCode::Constant ||
            entry.code[cursor + 1].op != OpCode::Constant ||
            entry.code[cursor + 2].op != OpCode::Constant) {
            continue;
        }
        std::string library = constant_text(entry, entry.code[cursor].operand);
        std::string symbol = constant_text(entry, entry.code[cursor + 1].operand);
        std::string signature = constant_text(entry, entry.code[cursor + 2].operand);
        size_t call_index = cursor + 3;
        if (entry.code[call_index].op == OpCode::Constant) {
            call_index++;
        }
        if (entry.code[call_index].op != OpCode::Call ||
            entry.code[call_index + 1].op != OpCode::DefineGlobal) {
            continue;
        }
        std::string name = constant_text(entry, entry.code[call_index + 1].operand);
        std::string import_library;
        if (call_index == index + 5) {
            import_library = constant_text(entry, entry.code[index + 4].operand);
        }
        extern_symbols[name] = symbol;
        extern_signatures[name] = parse_extern_signature(signature);
        collect_library(library, import_library);
    }
    auto main = function_indices.find("main");
    if (main == function_indices.end() && !native_options.library) {
        error = "LLVM backend: no main function found";
        return false;
    }
    {
        Type* i64_type = Type::getInt64Ty(context);
        for (size_t index = 0; index < program.functions.size(); index++) {
            const FunctionProto& proto = *program.functions[index];
            // a method takes its receiver before the declared parameters
            size_t value_count = proto.params.size() + (proto.is_method ? 1 : 0);
            std::vector<Type*> parameter_types(value_count, i64_type);
            parameter_types.push_back(i64_type);   // argc
            // a closure receives the frame it captured after argc
            if (nested_protos.count(static_cast<int>(index))) {
                parameter_types.push_back(i64_type);
            }
            FunctionType* function_type = FunctionType::get(i64_type, parameter_types, false);
            Function::Create(function_type, Function::ExternalLinkage,
                             "fn_" + std::to_string(index), module.get());
        }
    }
    // Library builds: a C-ABI wrapper named after every top-level function
    // (so another language can call it), and a constructor that runs the
    // module init and dll_main when the library loads.
    auto prepare_library = [&](std::string& error) -> bool {
        Type* i64_type = Type::getInt64Ty(context);
        Type* i32_type = Type::getInt32Ty(context);
        Type* i8_type = Type::getInt8Ty(context);
        Type* double_type = Type::getDoubleTy(context);
        Type* float_type = Type::getFloatTy(context);
        Type* void_type = Type::getVoidTy(context);
        Type* pointer_type = PointerType::get(context, 0);

        // the C type a Jaco parameter/return type crosses the ABI as
        auto c_type = [&](const std::string& jaco_type, bool& ok) -> Type* {
            ok = true;
            std::string base = base_type_name(jaco_type);
            if (jaco_type.find('&') != std::string::npos &&
                jaco_type.find('<') == std::string::npos &&
                jaco_type.compare(0, 3, "fn(") != 0) {
                return pointer_type;   // a reference is a pointer to the value
            }
            if (jaco_type.find('*') != std::string::npos ||
                jaco_type.find('[') != std::string::npos) {
                return pointer_type;
            }
            if (base == "string" || base == "char") return pointer_type;
            if (base == "bool" || base == "i1" || base == "u1") return i8_type;
            if (base == "f64" || base == "f16") return double_type;
            if (base == "f32") return float_type;
            if (base == "void") return void_type;
            if (base.size() > 1 && (base[0] == 'i' || base[0] == 'u') &&
                std::isdigit(static_cast<unsigned char>(base[1]))) {
                int bits = std::atoi(base.c_str() + 1);
                if (bits <= 64) {
                    return Type::getIntNTy(context, static_cast<unsigned>(bits));
                }
            }
            ok = false;
            return i64_type;
        };
        auto is_pointer_like = [&](const std::string& jaco_type) {
            std::string base = base_type_name(jaco_type);
            if (jaco_type.find('&') != std::string::npos &&
                jaco_type.find('<') == std::string::npos &&
                jaco_type.compare(0, 3, "fn(") != 0) {
                return true;
            }
            if (jaco_type.find('*') != std::string::npos ||
                jaco_type.find('[') != std::string::npos) {
                return true;
            }
            return base == "string" || base == "char";
        };
        // a C argument -> the i64 slot the function reads
        auto to_slot = [&](IRBuilder<>& b, Value* raw, const std::string& jaco_type) -> Value* {
            std::string base = base_type_name(jaco_type);
            if (is_pointer_like(jaco_type)) return b.CreatePtrToInt(raw, i64_type);
            if (base == "bool" || base == "i1" || base == "u1") return b.CreateZExt(raw, i64_type);
            if (base == "f64" || base == "f16") return b.CreateBitCast(raw, i64_type);
            if (base == "f32") return b.CreateBitCast(b.CreateFPExt(raw, double_type), i64_type);
            if (raw->getType()->isIntegerTy() && raw->getType()->getIntegerBitWidth() < 64) {
                bool signed_value = base.empty() || base[0] != 'u';
                return signed_value ? b.CreateSExt(raw, i64_type) : b.CreateZExt(raw, i64_type);
            }
            return raw;
        };
        // the i64 result -> the C return value
        auto from_slot = [&](IRBuilder<>& b, Value* slot, const std::string& jaco_type,
                             Type* target) -> Value* {
            std::string base = base_type_name(jaco_type);
            if (target->isPointerTy()) return b.CreateIntToPtr(slot, target);
            if (base == "bool" || base == "i1" || base == "u1") return b.CreateTrunc(slot, target);
            if (base == "f64" || base == "f16") return b.CreateBitCast(slot, target);
            if (base == "f32") return b.CreateFPTrunc(b.CreateBitCast(slot, double_type), target);
            if (target->isIntegerTy() && target->getIntegerBitWidth() < 64) {
                return b.CreateTrunc(slot, target);
            }
            return slot;
        };

        for (const auto& entry : function_indices) {
            const std::string& name = entry.first;
            if (name == "main" || name == "dll_main") {
                continue;
            }
            if (name.find('.') != std::string::npos || name.find('$') != std::string::npos) {
                continue;
            }
            if (module->getFunction(name)) {
                continue;   // an extern or another symbol already uses the name
            }
            const FunctionProto& proto =
                *program_chunk->functions[static_cast<size_t>(entry.second)];
            if (!proto.is_exported) {
                continue;   // only `export fn` is part of the library's API
            }
            if (proto.is_method || proto.variadic_index >= 0 || proto.params.size() > 8 ||
                proto.param_types.size() != proto.params.size()) {
                continue;
            }
            std::vector<Type*> c_params;
            bool ok = true;
            for (const std::string& param : proto.param_types) {
                c_params.push_back(c_type(param, ok));
                if (!ok) {
                    error = "LLVM backend: cannot export '" + name +
                            "': unsupported parameter type '" + param + "'";
                    return false;
                }
            }
            Type* c_result = c_type(proto.return_type, ok);
            if (!ok) {
                error = "LLVM backend: cannot export '" + name +
                        "': unsupported return type '" + proto.return_type + "'";
                return false;
            }
            Function* wrapper = Function::Create(
                FunctionType::get(c_result, c_params, false),
                Function::ExternalLinkage, name, module.get());
            if (native_options.shared && triple.isOSWindows()) {
                wrapper->setDLLStorageClass(GlobalValue::DLLExportStorageClass);
            }
            BasicBlock* block = BasicBlock::Create(context, "entry", wrapper);
            IRBuilder<> b(block);
            std::vector<Value*> call_args;
            auto argument = wrapper->arg_begin();
            for (const std::string& param : proto.param_types) {
                call_args.push_back(to_slot(b, &*argument, param));
                ++argument;
            }
            call_args.push_back(
                ConstantInt::get(i64_type, static_cast<long long>(proto.params.size())));
            Value* called = b.CreateCall(
                module->getFunction("fn_" + std::to_string(entry.second)), call_args);
            if (c_result->isVoidTy()) {
                b.CreateRetVoid();
            } else {
                b.CreateRet(from_slot(b, called, proto.return_type, c_result));
            }
            queue.push_back(entry.second);
        }

        // the module init (and dll_main) run when the library is loaded
        Function* init_function = Function::Create(
            FunctionType::get(void_type, {}, false), Function::InternalLinkage,
            "jaco_library_init", module.get());
        BasicBlock* init_block = BasicBlock::Create(context, "entry", init_function);
        IRBuilder<> init_builder(init_block);
        if (program_chunk->entry >= 0) {
            init_builder.CreateCall(
                module->getFunction("fn_" + std::to_string(program_chunk->entry)),
                {ConstantInt::get(i64_type, 0)});
        }
        const bool windows_target = triple.isOSWindows();
        auto dll_main = function_indices.find("dll_main");
        if (native_options.shared && windows_target && dll_main == function_indices.end()) {
            error = "LLVM backend: a Windows shared library needs a dll_main function "
                    "(the DLL entry point)";
            return false;
        }
        // dll_main(HINSTANCE, DWORD reason, LPVOID reserved): the declared
        // parameters it has are filled, the rest are zero
        auto call_dll_main = [&](IRBuilder<>& b, Value* hinstance, Value* reason,
                                 Value* reserved) {
            const FunctionProto& dll_proto =
                *program_chunk->functions[static_cast<size_t>(dll_main->second)];
            std::vector<Value*> values = {hinstance, reason, reserved};
            std::vector<Value*> dll_args;
            for (size_t index = 0; index < dll_proto.params.size(); index++) {
                dll_args.push_back(index < values.size()
                    ? values[index] : static_cast<Value*>(ConstantInt::get(i64_type, 0)));
            }
            dll_args.push_back(
                ConstantInt::get(i64_type, static_cast<long long>(dll_proto.params.size())));
            b.CreateCall(
                module->getFunction("fn_" + std::to_string(dll_main->second)), dll_args);
        };
        if (dll_main != function_indices.end()) {
            queue.push_back(dll_main->second);
            // a DLL calls it from DllMain; everywhere else the load-time
            // constructor stands in for the attach notification (reason 1)
            if (!(native_options.shared && windows_target)) {
                call_dll_main(init_builder, ConstantInt::get(i64_type, 0),
                              ConstantInt::get(i64_type, 1),
                              ConstantInt::get(i64_type, 0));
            }
        }
        init_builder.CreateRetVoid();
        StructType* ctor_type = StructType::get(context, {i32_type, pointer_type, pointer_type});
        llvm::Constant* ctor_entry = ConstantStruct::get(
            ctor_type, {ConstantInt::get(i32_type, 65535), init_function,
                        ConstantPointerNull::get(cast<PointerType>(pointer_type))});
        ArrayType* ctor_array = ArrayType::get(ctor_type, 1);
        new GlobalVariable(*module, ctor_array, false, GlobalValue::AppendingLinkage,
                           ConstantArray::get(ctor_array, {ctor_entry}),
                           "llvm.global_ctors");
        if (native_options.shared && windows_target && dll_main != function_indices.end()) {
            // the real Windows entry point: BOOL DllMain(HINSTANCE, DWORD, LPVOID)
            Function* dll_function = Function::Create(
                FunctionType::get(i32_type, {pointer_type, i32_type, pointer_type}, false),
                Function::ExternalLinkage, "DllMain", module.get());
            BasicBlock* dll_block = BasicBlock::Create(context, "entry", dll_function);
            BasicBlock* dll_call = BasicBlock::Create(context, "dll_main", dll_function);
            BasicBlock* dll_done = BasicBlock::Create(context, "done", dll_function);
            IRBuilder<> dll_builder(dll_block);
            Value* hinstance =
                dll_builder.CreatePtrToInt(&*dll_function->arg_begin(), i64_type);
            Value* reason32 = &*(dll_function->arg_begin() + 1);
            Value* reason = dll_builder.CreateZExt(reason32, i64_type);
            Value* reserved =
                dll_builder.CreatePtrToInt(&*(dll_function->arg_begin() + 2), i64_type);
            // only process-level events reach Jaco: calling arbitrary code for
            // every thread under the loader lock is the risky part
            dll_builder.CreateCondBr(
                dll_builder.CreateOr(
                    dll_builder.CreateICmpEQ(reason32, ConstantInt::get(i32_type, 1)),
                    dll_builder.CreateICmpEQ(reason32, ConstantInt::get(i32_type, 0))),
                dll_call, dll_done);
            dll_builder.SetInsertPoint(dll_call);
            call_dll_main(dll_builder, hinstance, reason, reserved);
            dll_builder.CreateBr(dll_done);
            dll_builder.SetInsertPoint(dll_done);
            dll_builder.CreateRet(ConstantInt::get(i32_type, 1));
        }
        return true;
    };

    // the module init function defines globals (enum members, global
    // variables, class metadata); compiling it first lets later functions see
    // their value shapes
    if (program.entry >= 0 && (main == function_indices.end() || program.entry != main->second)) {
        queue.push_back(program.entry);
    }
    if (main != function_indices.end()) {
        queue.push_back(main->second);
    }
    if (native_options.library) {
        if (!prepare_library(error)) {
            return false;
        }
    }
    while (!queue.empty()) {
        int index = queue.front();
        queue.erase(queue.begin());
        if (compiled.count(index)) {
            continue;
        }
        compiled.insert(index);
        if (!compile_function(index, error)) {
            return false;
        }
    }

    // C entry point: i32 main(i32 argc, i8** argv, i8** envp)
    if (main != function_indices.end()) {
    Type* i64_type = Type::getInt64Ty(context);
    Type* pointer_type = PointerType::get(context, 0);
    const FunctionProto& main_proto = *program.functions[static_cast<size_t>(main->second)];
    FunctionType* entry_type = FunctionType::get(
        Type::getInt32Ty(context),
        {Type::getInt32Ty(context), pointer_type, pointer_type}, false);
    Function* entry_function = Function::Create(
        entry_type, Function::ExternalLinkage, "main", module.get());
    BasicBlock* entry_block = BasicBlock::Create(context, "entry", entry_function);
    IRBuilder<> builder(context);
    builder.SetInsertPoint(entry_block);
    if (!malloc_function) {
        malloc_function = Function::Create(
            FunctionType::get(pointer_type, {i64_type}, false),
            Function::ExternalLinkage, "malloc", module.get());
    }
    Value* argc = builder.CreateSExt(&*entry_function->arg_begin(), i64_type);
    Value* os_argv = &*(entry_function->arg_begin() + 1);
    Value* os_envp = &*(entry_function->arg_begin() + 2);
    if (program.entry >= 0 && program.entry != main->second) {
        // run the module init (global and enum constants) before main
        builder.CreateCall(
            module->getFunction("fn_" + std::to_string(program.entry)), {argc});
    }
    // VM-style array: [count][capacity][element pointers...]
    auto build_string_array = [&](Value* count, Value* source) -> Value* {
        Value* memory = builder.CreateCall(
            malloc_function,
            {builder.CreateMul(
                builder.CreateAdd(count, ConstantInt::get(i64_type, 2)),
                ConstantInt::get(i64_type, 8))});
        builder.CreateStore(count, builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 0)));
        builder.CreateStore(count, builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 1)));
        BasicBlock* loop = BasicBlock::Create(context, "copy_loop", entry_function);
        BasicBlock* done = BasicBlock::Create(context, "copy_done", entry_function);
        BasicBlock* before = builder.GetInsertBlock();
        builder.CreateBr(loop);
        builder.SetInsertPoint(loop);
        PHINode* index = builder.CreatePHI(i64_type, 2);
        index->addIncoming(ConstantInt::get(i64_type, 0), before);
        Value* element = builder.CreateLoad(
            i64_type, builder.CreateGEP(i64_type, source, index));
        builder.CreateStore(element, builder.CreateGEP(
            i64_type, memory, builder.CreateAdd(index, ConstantInt::get(i64_type, 2))));
        Value* next = builder.CreateAdd(index, ConstantInt::get(i64_type, 1));
        index->addIncoming(next, loop);
        builder.CreateCondBr(builder.CreateICmpSGE(next, count), done, loop);
        builder.SetInsertPoint(done);
        return builder.CreatePtrToInt(memory, i64_type);
    };
    Value* env_count = nullptr;
    if (main_proto.params.size() >= 3) {
        // the environment block is a NULL-terminated array of strings
        BasicBlock* count_loop = BasicBlock::Create(context, "env_count", entry_function);
        BasicBlock* count_done = BasicBlock::Create(context, "env_counted", entry_function);
        BasicBlock* before = builder.GetInsertBlock();
        builder.CreateBr(count_loop);
        builder.SetInsertPoint(count_loop);
        PHINode* index = builder.CreatePHI(i64_type, 2);
        index->addIncoming(ConstantInt::get(i64_type, 0), before);
        Value* entry_value = builder.CreateLoad(
            i64_type, builder.CreateGEP(i64_type, os_envp, index));
        Value* next = builder.CreateAdd(index, ConstantInt::get(i64_type, 1));
        index->addIncoming(next, count_loop);
        builder.CreateCondBr(
            builder.CreateICmpEQ(entry_value, ConstantInt::get(i64_type, 0)),
            count_done, count_loop);
        builder.SetInsertPoint(count_done);
        env_count = index;
    }
    std::vector<Value*> call_args;
    for (size_t parameter = 0; parameter < main_proto.params.size(); parameter++) {
        if (parameter == 0) {
            call_args.push_back(argc);
        } else if (parameter == 1) {
            call_args.push_back(build_string_array(argc, os_argv));
        } else if (parameter == 2) {
            call_args.push_back(build_string_array(env_count, os_envp));
        } else {
            call_args.push_back(ConstantInt::get(i64_type, 0));
        }
    }
    call_args.push_back(argc);
    Value* result = builder.CreateCall(
        module->getFunction("fn_" + std::to_string(main->second)), call_args);
    builder.CreateRet(builder.CreateTrunc(result, Type::getInt32Ty(context)));
    }

    std::string verify_error;
    raw_string_ostream verify_stream(verify_error);
    if (verifyModule(*module, &verify_stream)) {
        error = "LLVM backend: generated invalid IR: " + verify_stream.str();
        return false;
    }

    // JACO_DUMP_IR=1 writes the unoptimized IR next to the object file
    if (std::getenv("JACO_DUMP_IR")) {
        std::error_code ir_error;
        raw_fd_ostream ir_stream(path + ".ll", ir_error, sys::fs::OF_None);
        module->print(ir_stream, nullptr);
    }

    std::string lookup_error;
    module->setTargetTriple(triple);
    const Target* target = TargetRegistry::lookupTarget(triple, lookup_error);
    if (!target) {
        error = "LLVM backend: " + lookup_error;
        return false;
    }
    TargetOptions target_options;
    std::optional<Reloc::Model> relocation;
    if (native_options.shared) {
        relocation = Reloc::PIC_;   // a shared library must be position independent
    }
    std::unique_ptr<TargetMachine> machine(target->createTargetMachine(
        triple, "generic", "", target_options, relocation));
    if (!machine) {
        error = "LLVM backend: cannot create a target machine";
        return false;
    }
    module->setDataLayout(machine->createDataLayout());

    LoopAnalysisManager loop_analyses;
    FunctionAnalysisManager function_analyses;
    CGSCCAnalysisManager cgscc_analyses;
    ModuleAnalysisManager module_analyses;
    PassBuilder pass_builder(context, machine.get());
    pass_builder.registerModuleAnalyses(module_analyses);
    pass_builder.registerCGSCCAnalyses(cgscc_analyses);
    pass_builder.registerFunctionAnalyses(function_analyses);
    pass_builder.registerLoopAnalyses(loop_analyses);
    pass_builder.crossRegisterProxies(loop_analyses, function_analyses, cgscc_analyses,
                                     module_analyses);
    OptimizationLevel pipeline_level = OptimizationLevel::O2;
    if (optimization_level <= 0) pipeline_level = OptimizationLevel::O0;
    else if (optimization_level == 1) pipeline_level = OptimizationLevel::O1;
    else if (optimization_level == 2) pipeline_level = OptimizationLevel::O2;
    else pipeline_level = OptimizationLevel::O3;
    ModulePassManager passes = pass_builder.buildPerModuleDefaultPipeline(pipeline_level);
    passes.run(*module, module_analyses);

    std::error_code file_error;
    raw_fd_ostream stream(path, file_error, sys::fs::OF_None);
    if (file_error) {
        error = "LLVM backend: cannot write '" + path + "': " + file_error.message();
        return false;
    }
    legacy::PassManager emit_passes;
    if (machine->addPassesToEmitFile(emit_passes, stream, nullptr, CodeGenFileType::ObjectFile)) {
        error = "LLVM backend: the target cannot emit an object file";
        return false;
    }
    emit_passes.run(*module);
    stream.flush();
    if (link_info) {
        auto dedupe = [](std::vector<std::string>& values) {
            std::set<std::string> seen;
            std::vector<std::string> unique;
            for (const std::string& value : values) {
                if (seen.insert(value).second) {
                    unique.push_back(value);
                }
            }
            values = unique;
        };
        dedupe(link_libraries);
        dedupe(runtime_libraries);
        link_info->link_libraries = link_libraries;
        link_info->runtime_libraries = runtime_libraries;
    }
    return true;
}

bool Emitter::compile_function(int proto_index, std::string& error) {
    const FunctionProto& proto = *program_chunk->functions[static_cast<size_t>(proto_index)];
    auto fail = [&error, &proto](const std::string& message) {
        error = "LLVM backend: " + message + " in function '" + proto.name + "'";
        return false;
    };
    if (proto.params.size() > 100) {
        return fail("too many parameters");
    }

    Type* i64_type = Type::getInt64Ty(context);
    Type* double_type = Type::getDoubleTy(context);
    Function* function = module->getFunction("fn_" + std::to_string(proto_index));
    if (!function || !function->empty()) {
        return fail("internal: function was not declared");
    }
    // internal: fn_N is a per-compilation name, so two Jaco objects (an app
    // and a static library) must not collide on it; the exported wrappers are
    // the external names. An unused proto keeps its external declaration.
    function->setLinkage(GlobalValue::InternalLinkage);
    size_t parameter_index = 0;
    for (Argument& argument : function->args()) {
        argument.setName("arg" + std::to_string(parameter_index++));
    }

    IRBuilder<> builder(context);
    BasicBlock* entry_block = BasicBlock::Create(context, "entry", function);
    builder.SetInsertPoint(entry_block);

    const int locals_count = static_cast<int>(proto.locals.size());
    const bool is_nested = nested_protos.count(proto_index) > 0;
    const bool frame_escapes = captured_frames.count(proto_index) > 0;
    // a function whose frame a closure captures keeps its locals in a heap
    // block [parent][slots...] so they outlive the call; a nested function
    // that is not captured itself only needs the parent link on the stack
    Value* frame_pointer = nullptr;
    if (is_nested || frame_escapes) {
        if (frame_escapes) {
            if (!malloc_function) {
                malloc_function = Function::Create(
                    FunctionType::get(PointerType::get(context, 0), {i64_type}, false),
                    Function::ExternalLinkage, "malloc", module.get());
            }
            frame_pointer = builder.CreateCall(
                malloc_function,
                {ConstantInt::get(i64_type, static_cast<long long>((locals_count + 1) * 8))});
        } else {
            frame_pointer = builder.CreateAlloca(
                i64_type, ConstantInt::get(i64_type, locals_count + 1), "frame");
        }
        builder.CreateStore(
            is_nested
                ? static_cast<Value*>(&*(function->arg_end() - 1))
                : static_cast<Value*>(ConstantInt::get(i64_type, 0)),
            frame_pointer);
    }
    std::vector<Value*> local_slots;
    for (int index = 0; index < locals_count; index++) {
        Value* slot = frame_pointer
            ? builder.CreateGEP(i64_type, frame_pointer,
                                ConstantInt::get(i64_type, index + 1))
            : static_cast<Value*>(builder.CreateAlloca(
                  i64_type, nullptr, "local" + std::to_string(index)));
        builder.CreateStore(ConstantInt::get(i64_type, 0), slot);
        local_slots.push_back(slot);
    }
    AllocaInst* argc_slot = builder.CreateAlloca(i64_type, nullptr, "argc");

    int eval_depth = 0;
    std::vector<Meta> meta(512);
    std::vector<Meta> slot_meta(static_cast<size_t>(locals_count));
    // a method's slot 0 is `this` (the receiver); its declared parameters
    // follow
    const size_t this_offset = proto.is_method ? 1 : 0;
    if (this_offset && !slot_meta.empty()) {
        auto owner = method_owners.find(proto_index);
        slot_meta[0].kind = Kind::Object;
        slot_meta[0].class_name = owner != method_owners.end() ? owner->second : "";
    }
    // parameters carry their declared type, so string and float parameters
    // are not mistaken for integers, and object parameters know their class
    for (size_t index = 0; index < proto.param_types.size(); index++) {
        if (this_offset + index < slot_meta.size()) {
            slot_meta[this_offset + index] = meta_for_declared_type(proto.param_types[index]);
        }
    }
    // the variadic parameter collects the rest of the arguments as an array
    if (proto.variadic_index >= 0 &&
        this_offset + static_cast<size_t>(proto.variadic_index) < slot_meta.size()) {
        size_t slot = this_offset + static_cast<size_t>(proto.variadic_index);
        slot_meta[slot] = Meta{};
        slot_meta[slot].kind = Kind::Array;
        // an `any...` pack holds one box per argument
        if (static_cast<size_t>(proto.variadic_index) < proto.param_types.size() &&
            base_type_name(proto.param_types[static_cast<size_t>(proto.variadic_index)]) ==
                "any") {
            slot_meta[slot].class_name = "<any>";
            slot_meta[slot].dynamic = true;
        }
    }
    std::map<size_t, std::string> function_names;


    std::vector<AllocaInst*> temp_slots;
    IRBuilder<> entry_builder(entry_block, entry_block->begin());
    auto temp = [&](int depth) {
        while (static_cast<int>(temp_slots.size()) <= depth) {
            temp_slots.push_back(entry_builder.CreateAlloca(
                i64_type, nullptr, "temp" + std::to_string(temp_slots.size())));
        }
        return temp_slots[static_cast<size_t>(depth)];
    };
    auto load = [&](int depth) { return builder.CreateLoad(i64_type, temp(depth)); };
    auto push = [&](Value* value, Kind kind) {
        builder.CreateStore(value, temp(eval_depth));
        Meta fresh;
        fresh.kind = kind;
        meta[static_cast<size_t>(eval_depth)] = fresh;
        eval_depth++;
    };
    auto pop_meta = [&]() {
        eval_depth--;
        return meta[static_cast<size_t>(eval_depth)];
    };
    auto replace_top = [&](Value* value, Kind kind) {
        builder.CreateStore(value, temp(eval_depth - 1));
        Meta fresh;
        fresh.kind = kind;
        meta[static_cast<size_t>(eval_depth - 1)] = fresh;
    };
    auto to_double_value = [&](Value* raw, Kind kind) -> Value* {
        if (kind == Kind::Float) {
            return builder.CreateBitCast(raw, double_type);
        }
        return builder.CreateSIToFP(raw, double_type);
    };

    // frames of functions whose locals a closure captures are heap blocks
    // [parent][slots...]; the chain is walked by depth at compile time
    auto frame_element = [&](Value* frame, int index) -> Value* {
        return builder.CreateGEP(i64_type, builder.CreateIntToPtr(
            frame, PointerType::get(context, 0)), ConstantInt::get(i64_type, index));
    };
    auto load_parent_frame = [&](Value* frame) -> Value* {
        BasicBlock* before = builder.GetInsertBlock();
        BasicBlock* loaded = BasicBlock::Create(context, "parent_load", function);
        BasicBlock* done = BasicBlock::Create(context, "parent_done", function);
        builder.CreateCondBr(
            builder.CreateICmpNE(frame, ConstantInt::get(i64_type, 0)), loaded, done);
        builder.SetInsertPoint(loaded);
        Value* parent = builder.CreateLoad(i64_type, frame_element(frame, 0));
        BasicBlock* loaded_end = builder.GetInsertBlock();
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        PHINode* result = builder.CreatePHI(i64_type, 2);
        result->addIncoming(ConstantInt::get(i64_type, 0), before);
        result->addIncoming(parent, loaded_end);
        return result;
    };
    auto load_frame_slot = [&](Value* frame, int slot) -> Value* {
        BasicBlock* before = builder.GetInsertBlock();
        BasicBlock* loaded = BasicBlock::Create(context, "captured_load", function);
        BasicBlock* done = BasicBlock::Create(context, "captured_done", function);
        builder.CreateCondBr(
            builder.CreateICmpNE(frame, ConstantInt::get(i64_type, 0)), loaded, done);
        builder.SetInsertPoint(loaded);
        Value* value = builder.CreateLoad(i64_type, frame_element(frame, slot + 1));
        BasicBlock* loaded_end = builder.GetInsertBlock();
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        PHINode* result = builder.CreatePHI(i64_type, 2);
        result->addIncoming(ConstantInt::get(i64_type, 0), before);
        result->addIncoming(value, loaded_end);
        return result;
    };
    auto store_frame_slot = [&](Value* frame, int slot, Value* value) {
        BasicBlock* inside = BasicBlock::Create(context, "captured_set", function);
        BasicBlock* done = BasicBlock::Create(context, "captured_set_done", function);
        builder.CreateCondBr(
            builder.CreateICmpNE(frame, ConstantInt::get(i64_type, 0)), inside, done);
        builder.SetInsertPoint(inside);
        builder.CreateStore(value, frame_element(frame, slot + 1));
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
    };
    // the address of a captured slot, 0 when the frame is missing
    auto frame_slot_address = [&](Value* frame, int slot) -> Value* {
        BasicBlock* before = builder.GetInsertBlock();
        BasicBlock* inside = BasicBlock::Create(context, "captured_addr", function);
        BasicBlock* done = BasicBlock::Create(context, "captured_addr_done", function);
        builder.CreateCondBr(
            builder.CreateICmpNE(frame, ConstantInt::get(i64_type, 0)), inside, done);
        builder.SetInsertPoint(inside);
        Value* address = builder.CreatePtrToInt(frame_element(frame, slot + 1), i64_type);
        BasicBlock* inside_end = builder.GetInsertBlock();
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        PHINode* result = builder.CreatePHI(i64_type, 2);
        result->addIncoming(ConstantInt::get(i64_type, 0), before);
        result->addIncoming(address, inside_end);
        return result;
    };
    // load an i64 through a pointer, 0 for a null pointer
    auto load_through = [&](Value* address) -> Value* {
        BasicBlock* before = builder.GetInsertBlock();
        BasicBlock* loaded = BasicBlock::Create(context, "ref_load", function);
        BasicBlock* done = BasicBlock::Create(context, "ref_load_done", function);
        builder.CreateCondBr(
            builder.CreateICmpNE(address, ConstantInt::get(i64_type, 0)), loaded, done);
        builder.SetInsertPoint(loaded);
        Value* value = builder.CreateLoad(
            i64_type, builder.CreateIntToPtr(address, PointerType::get(context, 0)));
        BasicBlock* loaded_end = builder.GetInsertBlock();
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        PHINode* result = builder.CreatePHI(i64_type, 2);
        result->addIncoming(ConstantInt::get(i64_type, 0), before);
        result->addIncoming(value, loaded_end);
        return result;
    };
    // the shape of a slot in an enclosing function, by capture depth; false
    // only when the slot is out of range for an owner we can resolve
    auto captured_meta = [&](int depth, int slot, Meta& out) -> bool {
        int owner = proto_index;
        for (int level = 0; level < depth; level++) {
            auto parent = closure_parents.find(owner);
            if (parent == closure_parents.end()) {
                return true;
            }
            owner = parent->second;
        }
        const FunctionProto& owner_proto = *program_chunk->functions[static_cast<size_t>(owner)];
        if (slot < 0 || slot >= static_cast<int>(owner_proto.locals.size())) {
            return false;
        }
        auto shapes = proto_slot_meta.find(owner);
        if (shapes != proto_slot_meta.end() && slot < static_cast<int>(shapes->second.size())) {
            out = shapes->second[static_cast<size_t>(slot)];
        }
        return true;
    };

    // i64 slot -> C aggregate element (the VM reads object fields by name and
    // writes them with the field's declared C type)
    std::function<Value*(const ExternType&, Value*, const std::string&)> pack_extern;
    pack_extern = [&](const ExternType& type, Value* raw,
                      const std::string& class_name) -> Value* {
        using ExternKind = ExternType::Kind;
        switch (type.kind) {
            case ExternKind::Struct: {
                StructType* aggregate_type = cast<StructType>(extern_type(type));
                // a null object argument packs as a zero aggregate, like the
                // VM's missing fields; the field loads only run when non-null
                BasicBlock* before = builder.GetInsertBlock();
                BasicBlock* packed = BasicBlock::Create(context, "pack", function);
                BasicBlock* done = BasicBlock::Create(context, "pack_done", function);
                builder.CreateCondBr(
                    builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)), packed, done);
                builder.SetInsertPoint(packed);
                std::vector<Value*> elements;
                for (const auto& field : type.fields) {
                    int index = class_name.empty() ? -1 : field_index(class_name, field.first);
                    Value* field_raw = ConstantInt::get(i64_type, 0);
                    std::string field_class;
                    if (index >= 0) {
                        field_raw = builder.CreateLoad(
                            i64_type,
                            builder.CreateGEP(
                                i64_type, builder.CreateIntToPtr(raw, PointerType::get(context, 0)),
                                ConstantInt::get(i64_type, index)));
                        Meta declared =
                            meta_for_declared_type(field_declared_type(class_name, field.first));
                        if (declared.kind == Kind::Object) {
                            field_class = declared.class_name;
                        }
                    }
                    elements.push_back(pack_extern(field.second, field_raw, field_class));
                }
                Value* aggregate = UndefValue::get(aggregate_type);
                for (size_t index = 0; index < elements.size(); index++) {
                    aggregate = builder.CreateInsertValue(aggregate, elements[index], index);
                }
                BasicBlock* packed_end = builder.GetInsertBlock();
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                PHINode* result = builder.CreatePHI(aggregate_type, 2);
                result->addIncoming(llvm::Constant::getNullValue(aggregate_type), before);
                result->addIncoming(aggregate, packed_end);
                return result;
            }
            case ExternKind::Float: {
                Value* as_double = builder.CreateBitCast(raw, double_type);
                return type.bits == 32
                    ? builder.CreateFPTrunc(as_double, Type::getFloatTy(context))
                    : as_double;
            }
            case ExternKind::Bool:
                return builder.CreateTrunc(raw, Type::getInt8Ty(context));
            case ExternKind::Int: {
                int bits = std::min(std::max(type.bits, 8), 64);
                return builder.CreateTrunc(
                    raw, Type::getIntNTy(context, static_cast<unsigned>(bits)));
            }
            case ExternKind::Pointer:
            case ExternKind::String:
                return builder.CreateIntToPtr(raw, PointerType::get(context, 0));
            default:
                return ConstantInt::get(i64_type, 0);
        }
    };

    // C aggregate element -> i64 slot; a struct field becomes a fresh object
    std::function<Value*(const ExternType&, Value*, const std::string&)> unpack_extern;
    unpack_extern = [&](const ExternType& type, Value* element,
                        const std::string& field_name) -> Value* {
        using ExternKind = ExternType::Kind;
        switch (type.kind) {
            case ExternKind::Struct: {
                const ClassInfo* klass = find_class(type.name);
                if (!klass) {
                    return nullptr;
                }
                std::vector<std::string> layout = class_layout(klass->name);
                size_t slots = layout.empty() ? 1 : layout.size();
                Value* memory = builder.CreateCall(
                    malloc_function,
                    {ConstantInt::get(i64_type, static_cast<long long>(slots * 8))});
                for (size_t index = 0; index < slots; index++) {
                    builder.CreateStore(
                        ConstantInt::get(i64_type, 0),
                        builder.CreateGEP(i64_type, memory,
                                          ConstantInt::get(i64_type,
                                                           static_cast<long long>(index))));
                }
                for (size_t index = 0; index < type.fields.size(); index++) {
                    const auto& field = type.fields[index];
                    int slot = field_index(klass->name, field.first);
                    if (slot < 0) {
                        continue;
                    }
                    Value* field_value = unpack_extern(
                        field.second, builder.CreateExtractValue(element, index), field.first);
                    if (!field_value) {
                        return nullptr;
                    }
                    builder.CreateStore(
                        field_value,
                        builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, slot)));
                }
                return builder.CreatePtrToInt(memory, i64_type);
            }
            case ExternKind::Float: {
                Value* as_double = type.bits == 32
                    ? builder.CreateFPExt(element, double_type)
                    : element;
                return builder.CreateBitCast(as_double, i64_type);
            }
            case ExternKind::Bool:
                return builder.CreateZExt(element, i64_type);
            case ExternKind::Int: {
                return type.is_signed ? builder.CreateSExt(element, i64_type)
                                      : builder.CreateZExt(element, i64_type);
            }
            case ExternKind::Pointer:
            case ExternKind::String:
                return builder.CreatePtrToInt(element, i64_type);
            default:
                return ConstantInt::get(i64_type, 0);
        }
    };

    // the default initializer of a field, if the class (or an ancestor) has one
    auto default_for = [&](const std::string& class_name,
                           const std::string& field) -> GlobalVariable* {
        std::string current = class_name;
        for (int depth = 0; depth < 32 && !current.empty(); depth++) {
            auto found = field_default_slots.find(current + "::" + field);
            if (found != field_default_slots.end()) {
                return found->second;
            }
            const ClassInfo* klass = find_class(current);
            if (!klass) {
                break;
            }
            current = klass->parent;
        }
        return nullptr;
    };
    // a fresh instance: layout-sized block with the field defaults applied;
    // one hidden slot after the fields stores the runtime class id
    auto allocate_instance = [&](const std::string& class_name) -> Value* {
        std::vector<std::string> layout = class_layout(class_name);
        size_t slots = layout.size() + 1;
        Value* memory = builder.CreateCall(
            malloc_function,
            {ConstantInt::get(i64_type, static_cast<long long>(slots * 8))});
        for (size_t index = 0; index < layout.size(); index++) {
            GlobalVariable* initial = default_for(class_name, layout[index]);
            builder.CreateStore(
                initial ? builder.CreateLoad(i64_type, initial)
                        : static_cast<Value*>(ConstantInt::get(i64_type, 0)),
                builder.CreateGEP(i64_type, memory,
                                  ConstantInt::get(i64_type, static_cast<long long>(index))));
        }
        builder.CreateStore(
            ConstantInt::get(i64_type, class_id_of(class_name)),
            builder.CreateGEP(i64_type, memory,
                              ConstantInt::get(i64_type, static_cast<long long>(layout.size()))));
        return builder.CreatePtrToInt(memory, i64_type);
    };
    // the arguments (not the receiver) of a method or constructor call, with
    // the VM's parameter binding conversions, plus the trailing argc
    // Dynamic values: a box is a heap pair [tag, payload]; a null pointer is
    // null. The tag names the kind, object tags are 100 + class id and a
    // bound method is 10000 + proto index.
    auto make_box = [&](Value* tag, Value* payload) -> Value* {
        Value* memory = builder.CreateCall(malloc_function, {ConstantInt::get(i64_type, 16)});
        builder.CreateStore(tag, memory);
        builder.CreateStore(payload,
                            builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 1)));
        return builder.CreatePtrToInt(memory, i64_type);
    };
    auto box_value = [&](Value* raw, const Meta& value) -> Value* {
        if (value.kind == Kind::Box) {
            return raw;   // already tagged
        }
        if (value.kind == Kind::Null) {
            return ConstantInt::get(i64_type, 0);
        }
        switch (value.kind) {
            case Kind::Object: {
                // the instance knows its runtime class, so inherited
                // overrides dispatch right; a null object is a null box
                BasicBlock* before = builder.GetInsertBlock();
                BasicBlock* nonnull = BasicBlock::Create(context, "box", function);
                BasicBlock* done = BasicBlock::Create(context, "box_done", function);
                builder.CreateCondBr(
                    builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)), nonnull, done);
                builder.SetInsertPoint(nonnull);
                Value* stored = builder.CreateLoad(
                    i64_type,
                    builder.CreateGEP(
                        i64_type, builder.CreateIntToPtr(raw, PointerType::get(context, 0)),
                        ConstantInt::get(
                            i64_type,
                            static_cast<long long>(class_layout(value.class_name).size()))));
                Value* boxed = make_box(
                    builder.CreateAdd(stored, ConstantInt::get(i64_type, 100)), raw);
                BasicBlock* nonnull_end = builder.GetInsertBlock();
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                PHINode* result = builder.CreatePHI(i64_type, 2, "boxed");
                result->addIncoming(ConstantInt::get(i64_type, 0), before);
                result->addIncoming(boxed, nonnull_end);
                return result;
            }
            case Kind::Bool:
                return make_box(ConstantInt::get(i64_type, 1), raw);
            case Kind::Int:
                return make_box(ConstantInt::get(i64_type, 2), raw);
            case Kind::Float:
                return make_box(ConstantInt::get(i64_type, 3), raw);
            case Kind::String:
                return make_box(ConstantInt::get(i64_type, 4), raw);
            case Kind::Method:
                return make_box(ConstantInt::get(i64_type, 7), raw);
            default:
                // arrays, classes and string arrays have no dynamic operations
                return nullptr;
        }
    };

    // a callable value: a box whose tag names the proto and whose payload is a
    // record [thunk, captured frame]; a plain function reference has frame 0
    auto make_function_box = [&](int target_proto, Value* captured_frame) -> Value* {
        Function* thunk = function_thunk(target_proto);
        if (!thunk) {
            return nullptr;
        }
        Value* record = builder.CreateCall(malloc_function, {ConstantInt::get(i64_type, 16)});
        builder.CreateStore(builder.CreatePtrToInt(thunk, i64_type), record);
        builder.CreateStore(
            captured_frame,
            builder.CreateGEP(i64_type, record, ConstantInt::get(i64_type, 1)));
        return make_box(ConstantInt::get(i64_type, 10000 + target_proto),
                        builder.CreatePtrToInt(record, i64_type));
    };

    // a function value passed as an argument: a box whose tag names the proto
    // and whose payload is the uniform-signature thunk
    auto box_function = [&](int slot) -> Value* {
        auto token = function_names.find(static_cast<size_t>(slot));
        if (token == function_names.end()) {
            return nullptr;
        }
        auto target = function_indices.find(token->second);
        if (target == function_indices.end()) {
            return nullptr;
        }
        return make_function_box(target->second, ConstantInt::get(i64_type, 0));
    };

    // a VM-style [count][capacity][elements] array from stack slots
    auto pack_array = [&](int base_slot, int count, bool box_elements) -> Value* {
        Value* memory = builder.CreateCall(
            malloc_function,
            {ConstantInt::get(i64_type, static_cast<long long>((count + 2) * 8))});
        builder.CreateStore(ConstantInt::get(i64_type, count),
                            builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 0)));
        builder.CreateStore(ConstantInt::get(i64_type, count),
                            builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 1)));
        for (int index = 0; index < count; index++) {
            Value* element = load(base_slot + index);
            if (box_elements) {
                element = box_value(element, meta[static_cast<size_t>(base_slot + index)]);
                if (!element) {
                    return nullptr;
                }
            }
            builder.CreateStore(
                element,
                builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, index + 2)));
        }
        return builder.CreatePtrToInt(memory, i64_type);
    };
    auto marshal_args = [&](const FunctionProto& callee_proto, int callee_index,
                            int arg_count) -> std::vector<Value*> {
        std::vector<Value*> call_args;
        for (size_t index = 0; index < callee_proto.params.size(); index++) {
            if (callee_proto.variadic_index >= 0 &&
                static_cast<int>(index) == callee_proto.variadic_index) {
                // the variadic slot collects the remaining arguments; an
                // `any...` pack boxes each element with its static kind
                int extra = arg_count - static_cast<int>(index);
                bool box_elements = index < callee_proto.param_types.size() &&
                    base_type_name(callee_proto.param_types[index]) == "any";
                Value* packed = pack_array(
                    callee_index + 1 + static_cast<int>(index), extra > 0 ? extra : 0,
                    box_elements);
                if (!packed) {
                    return {};
                }
                call_args.push_back(packed);
                continue;
            }
            if (static_cast<int>(index) >= arg_count) {
                call_args.push_back(ConstantInt::get(i64_type, 0));
                continue;
            }
            int slot = callee_index + 1 + static_cast<int>(index);
            Value* raw = load(slot);
            // a `T&` parameter takes the address the caller already built
            if (index < callee_proto.param_types.size() &&
                callee_proto.param_types[index].find('&') != std::string::npos) {
                call_args.push_back(raw);
                continue;
            }
            bool dynamic_destination = index < callee_proto.param_types.size() &&
                base_type_name(callee_proto.param_types[index]) == "any" &&
                !is_aggregate_type(callee_proto.param_types[index]);
            Kind wanted = index < callee_proto.param_types.size()
                ? kind_of_declared_type(callee_proto.param_types[index])
                : Kind::Int;
            Kind argument = meta[static_cast<size_t>(slot)].kind;
            // a bare type parameter has no static kind, so a float would be
            // truncated to an integer and the generic body would compare the
            // wrong bits - reject instead of silently miscompiling
            std::string generic = index < callee_proto.param_types.size()
                ? base_type_name(callee_proto.param_types[index])
                : "";
            bool generic_destination = generic.size() == 1 &&
                std::isupper(static_cast<unsigned char>(generic[0])) && !find_class(generic);
            if (generic_destination && argument == Kind::Float) {
                fail("a float argument to the generic parameter '" + generic +
                     "' is not supported by the native backend (it has no static type); "
                     "use an explicitly typed f64 function (std::math::fmin/fmax)");
                return {};
            }
            if (!dynamic_destination) {
                if (wanted == Kind::Float && argument != Kind::Float) {
                    raw = builder.CreateBitCast(builder.CreateSIToFP(raw, double_type), i64_type);
                } else if (wanted != Kind::Float && argument == Kind::Float) {
                    raw = builder.CreateFPToSI(builder.CreateBitCast(raw, double_type), i64_type);
                }
            }
            // an `any` destination gets a tagged box
            if (dynamic_destination) {
                Value* boxed = box_value(raw, meta[static_cast<size_t>(slot)]);
                if (!boxed) {
                    return {};
                }
                raw = boxed;
            }
            // a function type takes a boxed function value
            if (index < callee_proto.param_types.size() &&
                callee_proto.param_types[index].compare(0, 3, "fn(") == 0 &&
                meta[static_cast<size_t>(slot)].kind != Kind::Box) {
                Value* boxed = box_function(slot);
                if (!boxed) {
                    return {};
                }
                raw = boxed;
            }
            call_args.push_back(raw);
        }
        call_args.push_back(ConstantInt::get(i64_type, arg_count));
        return call_args;
    };
    // the value shape of a call result; generics are erased, so a return type
    // that is a bare type parameter (a single uppercase letter) takes the
    // shape of the matching argument
    auto result_meta_for = [&](const FunctionProto& callee_proto, int callee_index,
                               int arg_count) -> Meta {
        Meta result = meta_for_declared_type(callee_proto.return_type);
        std::string base = base_type_name(callee_proto.return_type);
        if (base.size() == 1 && std::isupper(static_cast<unsigned char>(base[0])) && !find_class(base)) {
            for (size_t index = 0; index < callee_proto.param_types.size(); index++) {
                if (base_type_name(callee_proto.param_types[index]) == base &&
                    static_cast<int>(index) < arg_count) {
                    Meta given = meta[static_cast<size_t>(callee_index + 1 + static_cast<int>(index))];
                    result.kind = given.kind;
                    result.class_name = given.class_name;
                    result.dynamic = given.dynamic;
                    break;
                }
            }
        }
        return result;
    };
    // the integer a tagged box holds (0 for the other kinds), for arithmetic
    auto dynamic_int = [&](Value* raw) -> Value* {
        Type* pointer_type = PointerType::get(context, 0);
        BasicBlock* before = builder.GetInsertBlock();
        BasicBlock* loaded = BasicBlock::Create(context, "int_load", function);
        BasicBlock* done = BasicBlock::Create(context, "int_done", function);
        builder.CreateCondBr(
            builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)), loaded, done);
        builder.SetInsertPoint(loaded);
        Value* pointer = builder.CreateIntToPtr(raw, pointer_type);
        Value* tag = builder.CreateLoad(i64_type, pointer);
        Value* payload = builder.CreateLoad(
            i64_type,
            builder.CreateGEP(i64_type, pointer, ConstantInt::get(i64_type, 1)));
        Value* as_bool = builder.CreateZExt(
            builder.CreateICmpNE(payload, ConstantInt::get(i64_type, 0)), i64_type);
        Value* result = builder.CreateSelect(
            builder.CreateICmpEQ(tag, ConstantInt::get(i64_type, 2)), payload,
            builder.CreateSelect(
                builder.CreateICmpEQ(tag, ConstantInt::get(i64_type, 1)), as_bool,
                ConstantInt::get(i64_type, 0)));
        BasicBlock* loaded_end = builder.GetInsertBlock();
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        PHINode* phi = builder.CreatePHI(i64_type, 2);
        phi->addIncoming(ConstantInt::get(i64_type, 0), before);
        phi->addIncoming(result, loaded_end);
        return phi;
    };

    // a tagged box as a C string, by its runtime tag
    auto dynamic_text = [&](Value* raw) -> Value* {
        Type* pointer_type = PointerType::get(context, 0);
        BasicBlock* before = builder.GetInsertBlock();
        BasicBlock* loaded = BasicBlock::Create(context, "text_load", function);
        BasicBlock* done = BasicBlock::Create(context, "text_done", function);
        builder.CreateCondBr(
            builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)), loaded, done);
        builder.SetInsertPoint(loaded);
        Value* pointer = builder.CreateIntToPtr(raw, pointer_type);
        Value* tag = builder.CreateLoad(i64_type, pointer);
        Value* payload = builder.CreateLoad(
            i64_type, builder.CreateGEP(i64_type, pointer, ConstantInt::get(i64_type, 1)));
        Value* text = builder.CreateGlobalString("null");
        auto choose = [&](Value* condition, Value* candidate) {
            text = builder.CreateSelect(condition, candidate, text);
        };
        auto number_text = [&](const std::string& format, Value* argument) -> Value* {
            // heap, so the text survives this frame like a VM string
            Value* buffer = builder.CreateCall(
                malloc_function, {ConstantInt::get(i64_type, 64)});
            std::vector<Value*> call_args = {
                buffer, ConstantInt::get(i64_type, 64),
                builder.CreateGlobalString(format), argument};
            builder.CreateCall(snprintf_function, call_args);
            return buffer;
        };
        choose(builder.CreateICmpEQ(tag, ConstantInt::get(i64_type, 1)),
               builder.CreateSelect(
                   builder.CreateICmpNE(payload, ConstantInt::get(i64_type, 0)),
                   builder.CreateGlobalString("true"),
                   builder.CreateGlobalString("false")));
        choose(builder.CreateICmpEQ(tag, ConstantInt::get(i64_type, 2)),
               number_text("%lld", payload));
        choose(builder.CreateICmpEQ(tag, ConstantInt::get(i64_type, 3)),
               number_text("%.15g", builder.CreateBitCast(payload, double_type)));
        choose(builder.CreateICmpEQ(tag, ConstantInt::get(i64_type, 4)),
               builder.CreateIntToPtr(payload, pointer_type));
        for (size_t id = 0; id < class_names.size(); id++) {
            choose(builder.CreateICmpEQ(
                       tag, ConstantInt::get(i64_type, 100 + static_cast<long long>(id))),
                   builder.CreateGlobalString("<Object " + class_names[id] + ">"));
        }
        BasicBlock* loaded_end = builder.GetInsertBlock();
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        PHINode* text_phi = builder.CreatePHI(pointer_type, 2);
        text_phi->addIncoming(builder.CreateGlobalString("null"), before);
        text_phi->addIncoming(text, loaded_end);
        return text_phi;
    };

    // a value as the C string the VM's to_string would produce
    auto to_text = [&](Value* raw, Kind kind, const std::string& class_name,
                       bool unsigned_value) -> Value* {
        Type* i8_type = Type::getInt8Ty(context);
        auto format_into_scratch = [&](const std::string& format, Value* argument) -> Value* {
            // a heap string: the result outlives this frame (the VM's strings
            // are heap values too)
            Value* buffer = builder.CreateCall(
                malloc_function, {ConstantInt::get(i64_type, 64)});
            std::vector<Value*> call_args = {
                buffer, ConstantInt::get(i64_type, 64), builder.CreateGlobalString(format)};
            if (argument) {
                call_args.push_back(argument);
            }
            builder.CreateCall(snprintf_function, call_args);
            return buffer;
        };
        switch (kind) {
            case Kind::String:
                return raw;
            case Kind::Box:
                return builder.CreatePtrToInt(dynamic_text(raw), i64_type);
            case Kind::Float:
                return format_into_scratch("%.15g", builder.CreateBitCast(raw, double_type));
            case Kind::Bool:
                return builder.CreateSelect(
                    builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)),
                    builder.CreateGlobalString("true"), builder.CreateGlobalString("false"));
            case Kind::Null:
                return builder.CreateGlobalString("null");
            case Kind::Object:
                return builder.CreateGlobalString("<Object " + class_name + ">");
            case Kind::Class:
                return builder.CreateGlobalString("<Class " + class_name + ">");
            default:
                return format_into_scratch(unsigned_value ? "%llu" : "%lld", raw);
        }
    };
    // the VM's array + array (a new [count][capacity][elements] block)
    auto concat_arrays = [&](Value* first, Value* second) -> Value* {
        Type* pointer_type = PointerType::get(context, 0);
        Value* first_pointer = builder.CreateIntToPtr(first, pointer_type);
        Value* second_pointer = builder.CreateIntToPtr(second, pointer_type);
        Value* first_count = builder.CreateLoad(i64_type, first_pointer);
        Value* second_count = builder.CreateLoad(i64_type, second_pointer);
        Value* count = builder.CreateAdd(first_count, second_count);
        Value* memory = builder.CreateCall(
            malloc_function,
            {builder.CreateMul(
                builder.CreateAdd(count, ConstantInt::get(i64_type, 2)),
                ConstantInt::get(i64_type, 8))});
        builder.CreateStore(count, memory);
        builder.CreateStore(count, builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 1)));
        Value* two = ConstantInt::get(i64_type, 2);
        Value* eight = ConstantInt::get(i64_type, 8);
        builder.CreateCall(memcpy_function, {
            builder.CreateGEP(i64_type, memory, two),
            builder.CreateGEP(i64_type, first_pointer, two),
            builder.CreateMul(first_count, eight)});
        builder.CreateCall(memcpy_function, {
            builder.CreateGEP(i64_type, memory, builder.CreateAdd(first_count, two)),
            builder.CreateGEP(i64_type, second_pointer, two),
            builder.CreateMul(second_count, eight)});
        return builder.CreatePtrToInt(memory, i64_type);
    };

    // the VM's string + string (either side stringifies the other)

    auto concat_strings = [&](Value* first, Value* second) -> Value* {
        Type* i8_type = Type::getInt8Ty(context);
        Type* pointer_type = PointerType::get(context, 0);
        Value* first_pointer = builder.CreateIntToPtr(first, pointer_type);
        Value* second_pointer = builder.CreateIntToPtr(second, pointer_type);
        Value* first_length = builder.CreateCall(strlen_function, {first_pointer});
        Value* second_length = builder.CreateCall(strlen_function, {second_pointer});
        Value* total = builder.CreateAdd(
            builder.CreateAdd(first_length, second_length), ConstantInt::get(i64_type, 1));
        Value* memory = builder.CreateCall(malloc_function, {total});
        builder.CreateCall(memcpy_function, {memory, first_pointer, first_length});
        builder.CreateCall(memcpy_function, {
            builder.CreateGEP(i8_type, memory, first_length), second_pointer,
            builder.CreateAdd(second_length, ConstantInt::get(i64_type, 1))});
        return builder.CreatePtrToInt(memory, i64_type);
    };
    {
        size_t index = this_offset;
        auto argument = function->arg_begin();
        if (this_offset && !local_slots.empty()) {
            builder.CreateStore(&*argument, local_slots[0]);
            ++argument;
        }
        for (size_t parameter = 0; parameter < proto.params.size(); parameter++, ++argument, ++index) {
            builder.CreateStore(&*argument, local_slots[index]);
        }
        builder.CreateStore(&*argument, argc_slot);
    }
    if (proto.name == "main" && proto.params.size() >= 2) {
        // the entry wrapper hands main VM-style arrays of strings
        if (slot_meta.size() >= 2) {
            slot_meta[1].kind = Kind::StringArray;
        }
        if (proto.params.size() >= 3 && slot_meta.size() >= 3) {
            slot_meta[2].kind = Kind::StringArray;
        }
    }

    if (!printf_function) {
        printf_function = Function::Create(
            FunctionType::get(Type::getInt32Ty(context), {PointerType::get(context, 0)}, true),
            Function::ExternalLinkage, "printf", module.get());
    }
    if (!malloc_function) {
        malloc_function = Function::Create(
            FunctionType::get(PointerType::get(context, 0), {i64_type}, false),
            Function::ExternalLinkage, "malloc", module.get());
    }
    if (!strlen_function) {
        strlen_function = Function::Create(
            FunctionType::get(i64_type, {PointerType::get(context, 0)}, false),
            Function::ExternalLinkage, "strlen", module.get());
    }
    if (!strcmp_function) {
        strcmp_function = Function::Create(
            FunctionType::get(Type::getInt32Ty(context),
                              {PointerType::get(context, 0), PointerType::get(context, 0)}, false),
            Function::ExternalLinkage, "strcmp", module.get());
    }
    if (!snprintf_function) {
        snprintf_function = Function::Create(
            FunctionType::get(Type::getInt32Ty(context),
                              {PointerType::get(context, 0), i64_type,
                               PointerType::get(context, 0)},
                              true),
            Function::ExternalLinkage, "snprintf", module.get());
    }
    if (!memcpy_function) {
        memcpy_function = Function::Create(
            FunctionType::get(PointerType::get(context, 0),
                              {PointerType::get(context, 0), PointerType::get(context, 0),
                               i64_type},
                              false),
            Function::ExternalLinkage, "memcpy", module.get());
    }

    std::vector<BasicBlock*> blocks(proto.code.size());
    for (size_t pc = 0; pc < proto.code.size(); pc++) {
        blocks[pc] = BasicBlock::Create(context, "pc" + std::to_string(pc), function);
    }
    builder.CreateBr(blocks[0]);

    std::map<size_t, int> target_depth;
    std::map<size_t, std::vector<Meta>> target_meta;
    std::map<size_t, int> passed_depth;
    bool reachable = true;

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
            std::vector<Meta>& snapshot = target_meta[target];
            for (int index = 0; index < eval_depth && index < static_cast<int>(snapshot.size()); index++) {
                if (snapshot[static_cast<size_t>(index)].kind != meta[static_cast<size_t>(index)].kind) {
                    snapshot[static_cast<size_t>(index)].kind = Kind::Int;
                }
            }
            return true;
        }
        target_depth[target] = eval_depth;
        target_meta[target].assign(meta.begin(), meta.begin() + eval_depth);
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
            std::vector<Meta>& snapshot = target_meta[pc];
            for (int index = 0; index < eval_depth && index < static_cast<int>(snapshot.size()); index++) {
                meta[static_cast<size_t>(index)] = snapshot[static_cast<size_t>(index)];
            }
            reachable = true;
        }
        passed_depth[pc] = eval_depth;
        if (blocks[pc]->hasTerminator()) {
            continue;
        }
        builder.SetInsertPoint(blocks[pc]);

        switch (inst.op) {
            case OpCode::Constant: {
                const Constant& constant = proto.constants[static_cast<size_t>(inst.operand)];
                if (constant.kind_value == ConstantKind::Int) {
                    if (constant.int_value > static_cast<__int128>(9223372036854775807LL) ||
                        constant.int_value < static_cast<__int128>(-9223372036854775807LL - 1)) {
                        return fail("integer constant does not fit in 64 bits");
                    }
                    push(ConstantInt::get(i64_type, static_cast<long long>(constant.int_value)),
                         Kind::Int);
                    meta[static_cast<size_t>(eval_depth - 1)].is_constant = true;
                    meta[static_cast<size_t>(eval_depth - 1)].constant_value =
                        static_cast<long long>(constant.int_value);
                } else if (constant.kind_value == ConstantKind::Float) {
                    push(ConstantInt::get(i64_type, bits_of(constant.float_value)), Kind::Float);
                } else {
                    push(builder.CreatePtrToInt(
                             builder.CreateGlobalString(constant.string_value), i64_type),
                         Kind::String);
                }
                break;
            }
            case OpCode::Null: push(ConstantInt::get(i64_type, 0), Kind::Null); break;
            case OpCode::True: push(ConstantInt::get(i64_type, 1), Kind::Bool); break;
            case OpCode::False: push(ConstantInt::get(i64_type, 0), Kind::Bool); break;
            case OpCode::Pop: pop_meta(); break;
            case OpCode::Dup: {
                Meta source = meta[static_cast<size_t>(eval_depth - 1)];
                builder.CreateStore(load(eval_depth - 1), temp(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = source;
                eval_depth++;
                break;
            }
            case OpCode::Dup2: {
                // a b -> a b a b
                Value* first = load(eval_depth - 2);
                Value* second = load(eval_depth - 1);
                Meta first_meta = meta[static_cast<size_t>(eval_depth - 2)];
                Meta second_meta = meta[static_cast<size_t>(eval_depth - 1)];
                builder.CreateStore(first, temp(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = first_meta;
                eval_depth++;
                builder.CreateStore(second, temp(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = second_meta;
                eval_depth++;
                break;
            }
            case OpCode::GetLocal: {
                if (inst.operand2 < 0) return fail("bad local slot");
                if (inst.operand == 0) {
                    if (inst.operand2 >= locals_count) return fail("bad local slot");
                    Meta stored = slot_meta[static_cast<size_t>(inst.operand2)];
                    push(builder.CreateLoad(i64_type, local_slots[static_cast<size_t>(inst.operand2)]),
                         stored.kind);
                    meta[static_cast<size_t>(eval_depth - 1)].unsigned_value = stored.unsigned_value;
                    meta[static_cast<size_t>(eval_depth - 1)].dynamic = stored.dynamic;
                    meta[static_cast<size_t>(eval_depth - 1)].class_name = stored.class_name;
                    meta[static_cast<size_t>(eval_depth - 1)].method_name = stored.method_name;
                    meta[static_cast<size_t>(eval_depth - 1)].closure_proto = stored.closure_proto;
                    meta[static_cast<size_t>(eval_depth - 1)].pointee_kind = stored.pointee_kind;
                    meta[static_cast<size_t>(eval_depth - 1)].pointee_class = stored.pointee_class;
                    meta[static_cast<size_t>(eval_depth - 1)].pointee_known = stored.pointee_known;
                    break;
                }
                if (!is_nested) {
                    return fail("a closure over a module-level local is not supported");
                }
                Value* target = builder.CreateLoad(i64_type, frame_pointer);
                for (int depth = 1; depth < inst.operand; depth++) {
                    target = load_parent_frame(target);
                }
                Meta captured;
                if (!captured_meta(inst.operand, inst.operand2, captured)) {
                    return fail("bad captured local slot");
                }
                push(load_frame_slot(target, inst.operand2), captured.kind);
                Meta& result = meta[static_cast<size_t>(eval_depth - 1)];
                result.unsigned_value = captured.unsigned_value;
                result.dynamic = captured.dynamic;
                result.class_name = captured.class_name;
                result.method_name = captured.method_name;
                result.closure_proto = captured.closure_proto;
                result.pointee_kind = captured.pointee_kind;
                result.pointee_class = captured.pointee_class;
                result.pointee_known = captured.pointee_known;
                break;
            }
            case OpCode::SetLocal: {
                if (inst.operand2 < 0) return fail("bad local slot");
                if (inst.operand == 0) {
                    if (inst.operand2 >= locals_count) return fail("bad local slot");
                    builder.CreateStore(load(eval_depth - 1),
                                        local_slots[static_cast<size_t>(inst.operand2)]);
                    merge_meta(slot_meta[static_cast<size_t>(inst.operand2)],
                               meta[static_cast<size_t>(eval_depth - 1)]);
                    break;
                }
                if (!is_nested) {
                    return fail("a closure over a module-level local is not supported");
                }
                Value* target = builder.CreateLoad(i64_type, frame_pointer);
                for (int depth = 1; depth < inst.operand; depth++) {
                    target = load_parent_frame(target);
                }
                store_frame_slot(target, inst.operand2, load(eval_depth - 1));
                break;
            }
            case OpCode::GetRef: {
                if (inst.operand2 < 0) return fail("bad local slot");
                Value* address = nullptr;
                Meta pointee;
                if (inst.operand == 0) {
                    if (inst.operand2 >= locals_count) return fail("bad local slot");
                    address = builder.CreatePtrToInt(
                        local_slots[static_cast<size_t>(inst.operand2)], i64_type);
                    pointee = slot_meta[static_cast<size_t>(inst.operand2)];
                } else {
                    if (!is_nested) {
                        return fail("a closure over a module-level local is not supported");
                    }
                    Value* target = builder.CreateLoad(i64_type, frame_pointer);
                    for (int depth = 1; depth < inst.operand; depth++) {
                        target = load_parent_frame(target);
                    }
                    if (!captured_meta(inst.operand, inst.operand2, pointee)) {
                        return fail("bad captured local slot");
                    }
                    address = frame_slot_address(target, inst.operand2);
                }
                push(address, Kind::Int);
                Meta& result = meta[static_cast<size_t>(eval_depth - 1)];
                result.pointee_kind = pointee.kind;
                result.pointee_class = pointee.class_name;
                result.pointee_known = true;
                break;
            }
            case OpCode::LoadRef: {
                Meta source = meta[static_cast<size_t>(eval_depth - 1)];
                Value* loaded = load_through(load(eval_depth - 1));
                builder.CreateStore(loaded, temp(eval_depth - 1));
                Meta result;
                if (source.pointee_known) {
                    result.kind = source.pointee_kind;
                    result.class_name = source.pointee_class;
                }
                meta[static_cast<size_t>(eval_depth - 1)] = result;
                break;
            }
            case OpCode::StoreRef: {
                Value* address = load(eval_depth - 2);
                Value* new_value = load(eval_depth - 1);
                BasicBlock* inside = BasicBlock::Create(context, "ref_store", function);
                BasicBlock* done = BasicBlock::Create(context, "ref_store_done", function);
                builder.CreateCondBr(
                    builder.CreateICmpNE(address, ConstantInt::get(i64_type, 0)), inside, done);
                builder.SetInsertPoint(inside);
                builder.CreateStore(
                    new_value,
                    builder.CreateIntToPtr(address, PointerType::get(context, 0)));
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                // StoreRef leaves the stored value on the stack
                builder.CreateStore(new_value, temp(eval_depth - 2));
                meta[static_cast<size_t>(eval_depth - 2)] =
                    meta[static_cast<size_t>(eval_depth - 1)];
                eval_depth--;
                break;
            }
            case OpCode::GetGlobalRef: {
                std::string name = constant_text(proto, inst.operand);
                if (function_indices.count(name) || extern_signatures.count(name) ||
                    name == "__writeln" || name == "__write" || name == "__new_array" ||
                    name == "__alloc" || name == "__free" || name == "__cstr" ||
                    name == "__os" || name == "__pow" || name == "__sin" || name == "__cos" ||
                    name == "__log" || name == "__exp" || name == "__tan" || name == "syscall" ||
                    name == "__bind_extern" || name == "__type" ||
                    name == "std.io.println" || name == "std.io.print" || find_class(name)) {
                    return fail("cannot take the address of '" + name + "'");
                }
                Meta stored = global_meta[name];
                push(builder.CreatePtrToInt(global_slot(name), i64_type), Kind::Int);
                Meta& result = meta[static_cast<size_t>(eval_depth - 1)];
                result.pointee_kind = stored.kind;
                result.pointee_class = stored.class_name;
                result.pointee_known = true;
                break;
            }
            case OpCode::GetFieldRef: {
                std::string name = constant_text(proto, inst.operand);
                Meta source = meta[static_cast<size_t>(eval_depth - 1)];
                if (source.kind != Kind::Object) {
                    return fail("cannot take a reference to field '" + name +
                                "' of a value that is not an object");
                }
                int index = field_index(source.class_name, name);
                if (index < 0) {
                    return fail("class '" + source.class_name + "' has no field '" + name + "'");
                }
                Value* raw_pointer = load(eval_depth - 1);
                BasicBlock* inside = BasicBlock::Create(context, "field_ref_inside", function);
                BasicBlock* outside = BasicBlock::Create(context, "field_ref_outside", function);
                BasicBlock* done = BasicBlock::Create(context, "field_ref_done", function);
                builder.CreateCondBr(
                    builder.CreateICmpNE(raw_pointer, ConstantInt::get(i64_type, 0)),
                    inside, outside);
                builder.SetInsertPoint(inside);
                Value* address = builder.CreatePtrToInt(
                    builder.CreateGEP(
                        i64_type, builder.CreateIntToPtr(raw_pointer, PointerType::get(context, 0)),
                        ConstantInt::get(i64_type, index)),
                    i64_type);
                builder.CreateBr(done);
                builder.SetInsertPoint(outside);
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                PHINode* result = builder.CreatePHI(i64_type, 2, "field_ref");
                result->addIncoming(address, inside);
                result->addIncoming(ConstantInt::get(i64_type, 0), outside);
                builder.CreateStore(result, temp(eval_depth - 1));
                Meta pointee = meta_for_declared_type(field_declared_type(source.class_name, name));
                Meta& result_meta = meta[static_cast<size_t>(eval_depth - 1)];
                result_meta = Meta{};
                result_meta.kind = Kind::Int;
                result_meta.pointee_kind = pointee.kind;
                result_meta.pointee_class = pointee.class_name;
                result_meta.pointee_known = true;
                break;
            }
            case OpCode::GetIndexRef: {
                eval_depth -= 2;
                Meta source = meta[static_cast<size_t>(eval_depth)];
                if (source.kind == Kind::String) {
                    return fail("cannot take a reference to a string element (strings are immutable)");
                }
                Value* array = builder.CreateIntToPtr(load(eval_depth), PointerType::get(context, 0));
                Value* index_value = load(eval_depth + 1);
                Value* count = builder.CreateLoad(
                    i64_type, builder.CreateGEP(i64_type, array, ConstantInt::get(i64_type, 0)));
                Value* adjusted = builder.CreateAdd(
                    index_value,
                    builder.CreateSelect(
                        builder.CreateICmpSLT(index_value, ConstantInt::get(i64_type, 0)),
                        count, ConstantInt::get(i64_type, 0)));
                Value* in_range = builder.CreateAnd(
                    builder.CreateICmpSGE(adjusted, ConstantInt::get(i64_type, 0)),
                    builder.CreateICmpSLT(adjusted, count));
                Value* address = builder.CreateSelect(
                    in_range,
                    builder.CreatePtrToInt(
                        builder.CreateGEP(
                            i64_type, array,
                            builder.CreateAdd(adjusted, ConstantInt::get(i64_type, 2))),
                        i64_type),
                    ConstantInt::get(i64_type, 0));
                push(address, Kind::Int);
                Meta& result = meta[static_cast<size_t>(eval_depth - 1)];
                if (source.class_name == "<any>") {
                    result.pointee_kind = Kind::Box;
                    result.pointee_known = true;
                } else {
                    Meta element = array_element_meta(source.class_name);
                    if (element.kind != Kind::Int) {
                        result.pointee_kind = element.kind;
                        result.pointee_class = element.class_name;
                        result.pointee_known = true;
                    }
                }
                break;
            }
            case OpCode::GetGlobal: {
                std::string name = constant_text(proto, inst.operand);
                if (function_indices.count(name) || extern_signatures.count(name) ||
                    name == "__writeln" || name == "__write" || name == "__new_array" ||
                    name == "__alloc" || name == "__free" || name == "__cstr" ||
                    name == "__os" || name == "__pow" || name == "__sin" || name == "__cos" ||
                    name == "__log" || name == "__exp" || name == "__tan" || name == "syscall" ||
                    name == "__bind_extern" || name == "__type" ||
                    name == "__peek_i32" || name == "__poke_i32" ||
                    name == "__peek_i64" || name == "__poke_i64" ||
                    name == "__peek_f32" || name == "__poke_f32" ||
                    name == "__peek_f64" || name == "__poke_f64" ||
                    name == "__byte_at" ||
                    name == "std.io.println" || name == "std.io.print") {
                    function_names[static_cast<size_t>(eval_depth)] = name;
                    meta[static_cast<size_t>(eval_depth)].kind = Kind::Int;
                    builder.CreateStore(ConstantInt::get(i64_type, 0), temp(eval_depth));
                    eval_depth++;
                } else if (const ClassInfo* klass = find_class(name)) {
                    // a class value is a compile-time token: the native object
                    // model is static
                    meta[static_cast<size_t>(eval_depth)].kind = Kind::Class;
                    meta[static_cast<size_t>(eval_depth)].class_name = klass->name;
                    builder.CreateStore(ConstantInt::get(i64_type, 0), temp(eval_depth));
                    eval_depth++;
                } else {
                    // a global variable or enum member, initialized by the
                    // module init function (an unknown name stays null, as in
                    // the VM)
                    Meta stored = global_meta[name];
                    push(builder.CreateLoad(i64_type, global_slot(name)), stored.kind);
                    meta[static_cast<size_t>(eval_depth - 1)].unsigned_value =
                        stored.unsigned_value;
                    meta[static_cast<size_t>(eval_depth - 1)].class_name = stored.class_name;
                    meta[static_cast<size_t>(eval_depth - 1)].dynamic = stored.dynamic;
                }
                break;
            }
            case OpCode::DefineGlobal: {
                std::string name = constant_text(proto, inst.operand);
                builder.CreateStore(load(eval_depth - 1), global_slot(name));
                merge_meta(global_meta[name], meta[static_cast<size_t>(eval_depth - 1)]);
                pop_meta();
                break;
            }
            case OpCode::SetGlobal: {
                std::string name = constant_text(proto, inst.operand);
                builder.CreateStore(load(eval_depth - 1), global_slot(name));
                merge_meta(global_meta[name], meta[static_cast<size_t>(eval_depth - 1)]);
                break;
            }
            case OpCode::MakeClass: {
                if (proto_index != program_chunk->entry) {
                    return fail("class construction outside the module init");
                }
                Meta fresh;
                fresh.kind = Kind::Class;
                fresh.class_name = constant_text(proto, inst.operand);
                builder.CreateStore(ConstantInt::get(i64_type, 0), temp(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = fresh;
                eval_depth++;
                break;
            }
            case OpCode::Inherit:
                // the parent class is a compile-time token
                pop_meta();
                break;
            case OpCode::Method:
                pop_meta();
                pop_meta();
                break;
            case OpCode::ClassField: {
                // remember the default so instances start from it
                std::string name = constant_text(proto, inst.operand);
                Meta klass = meta[static_cast<size_t>(eval_depth - 2)];
                std::string class_name;
                if (klass.kind == Kind::Class) {
                    const ClassInfo* info = find_class(klass.class_name);
                    class_name = info ? info->name : klass.class_name;
                }
                if (!class_name.empty()) {
                    std::string key = class_name + "::" + name;
                    builder.CreateStore(load(eval_depth - 1), default_slot(key));
                }
                pop_meta();
                pop_meta();
                break;
            }
            case OpCode::MarkStruct:
                pop_meta();
                break;
            case OpCode::Closure: {
                if (proto_index == program_chunk->entry) {
                    // a function value is resolved by name at compile time
                    push(ConstantInt::get(i64_type, inst.operand), Kind::Int);
                    break;
                }
                if (!frame_pointer) {
                    return fail("internal: a closure was created without a frame");
                }
                Value* boxed = make_function_box(inst.operand, frame_pointer);
                if (!boxed) {
                    return fail("cannot create a closure for '" +
                                program_chunk->functions[static_cast<size_t>(inst.operand)]->name +
                                "' (variadic functions and methods are not values yet)");
                }
                push(boxed, Kind::Box);
                meta[static_cast<size_t>(eval_depth - 1)].closure_proto = inst.operand;
                break;
            }
            case OpCode::Add: case OpCode::Sub: case OpCode::Mul:
            case OpCode::BitAnd: case OpCode::BitOr: case OpCode::BitXor: {
                eval_depth -= 2;
                Kind right = meta[static_cast<size_t>(eval_depth + 1)].kind;
                Kind left = meta[static_cast<size_t>(eval_depth)].kind;
                Value* a = load(eval_depth);
                Value* b = load(eval_depth + 1);
                bool arithmetic = inst.op == OpCode::Add || inst.op == OpCode::Sub ||
                                  inst.op == OpCode::Mul;
                if (inst.op == OpCode::Add &&
                    (left == Kind::String || right == Kind::String)) {
                    Meta left_meta = meta[static_cast<size_t>(eval_depth)];
                    Meta right_meta = meta[static_cast<size_t>(eval_depth + 1)];
                    Value* first_text = to_text(a, left, left_meta.class_name,
                                                left_meta.unsigned_value);
                    Value* second_text = to_text(b, right, right_meta.class_name,
                                                 right_meta.unsigned_value);
                    push(concat_strings(first_text, second_text), Kind::String);
                    break;
                }
                if (inst.op == OpCode::Add && (left == Kind::Array || right == Kind::Array)) {
                    if (left != Kind::Array || right != Kind::Array) {
                        return fail("adding an array to a non-array is not supported");
                    }
                    std::string element_class = meta[static_cast<size_t>(eval_depth)].class_name;
                    const std::string& right_class =
                        meta[static_cast<size_t>(eval_depth + 1)].class_name;
                    if (element_class.empty()) {
                        element_class = right_class;
                    } else if (!right_class.empty() && element_class != right_class) {
                        element_class.clear();
                    }
                    push(concat_arrays(a, b), Kind::Array);
                    meta[static_cast<size_t>(eval_depth - 1)].class_name = element_class;
                    break;
                }
                if (arithmetic && (left == Kind::Float || right == Kind::Float)) {
                    Value* da = to_double_value(a, left);
                    Value* db = to_double_value(b, right);
                    Value* result = inst.op == OpCode::Add ? builder.CreateFAdd(da, db)
                                   : inst.op == OpCode::Sub ? builder.CreateFSub(da, db)
                                                           : builder.CreateFMul(da, db);
                    push(builder.CreateBitCast(result, i64_type), Kind::Float);
                    break;
                }
                if (left == Kind::Box) {
                    a = dynamic_int(a);
                }
                if (right == Kind::Box) {
                    b = dynamic_int(b);
                }
                Value* result = inst.op == OpCode::Add ? builder.CreateAdd(a, b)
                               : inst.op == OpCode::Sub ? builder.CreateSub(a, b)
                               : inst.op == OpCode::Mul ? builder.CreateMul(a, b)
                               : inst.op == OpCode::BitAnd ? builder.CreateAnd(a, b)
                               : inst.op == OpCode::BitOr ? builder.CreateOr(a, b)
                                                         : builder.CreateXor(a, b);
                push(result, Kind::Int);
                break;
            }
            case OpCode::Div: case OpCode::Mod: {
                eval_depth -= 2;
                Kind right = meta[static_cast<size_t>(eval_depth + 1)].kind;
                Kind left = meta[static_cast<size_t>(eval_depth)].kind;
                Value* a = load(eval_depth);
                Value* b = load(eval_depth + 1);
                if (left == Kind::Float || right == Kind::Float) {
                    Value* da = to_double_value(a, left);
                    Value* db = to_double_value(b, right);
                    Value* result = inst.op == OpCode::Div
                        ? builder.CreateFDiv(da, db)
                        : builder.CreateFRem(da, db);
                    push(builder.CreateBitCast(result, i64_type), Kind::Float);
                    break;
                }
                Value* zero = ConstantInt::get(i64_type, 0);
                Value* quotient = builder.CreateSDiv(a, b);
                Value* remainder = builder.CreateSRem(a, b);
                Value* safe_quotient = builder.CreateSelect(builder.CreateICmpEQ(b, zero), zero, quotient);
                Value* safe_remainder = builder.CreateSelect(builder.CreateICmpEQ(b, zero), zero, remainder);
                push(inst.op == OpCode::Div ? safe_quotient : safe_remainder, Kind::Int);
                break;
            }
            case OpCode::Pow: {
                eval_depth -= 2;
                Kind right = meta[static_cast<size_t>(eval_depth + 1)].kind;
                Kind left = meta[static_cast<size_t>(eval_depth)].kind;
                Value* a = load(eval_depth);
                Value* b = load(eval_depth + 1);
                if (!pow_function) {
                    pow_function = Function::Create(
                        FunctionType::get(double_type, {double_type, double_type}, false),
                        Function::ExternalLinkage, "pow", module.get());
                }
                Value* result = builder.CreateCall(pow_function,
                                                   {to_double_value(a, left), to_double_value(b, right)});
                push(builder.CreateBitCast(result, i64_type), Kind::Float);
                break;
            }
            case OpCode::Neg: {
                Kind operand = meta[static_cast<size_t>(eval_depth - 1)].kind;
                Value* value = load(eval_depth - 1);
                if (operand == Kind::Float) {
                    Value* as_double = builder.CreateBitCast(value, double_type);
                    replace_top(builder.CreateBitCast(builder.CreateFNeg(as_double), i64_type),
                                Kind::Float);
                } else {
                    replace_top(builder.CreateNeg(value), Kind::Int);
                }
                break;
            }
            case OpCode::Not: {
                Value* value = load(eval_depth - 1);
                Value* is_zero = builder.CreateICmpEQ(value, ConstantInt::get(i64_type, 0));
                replace_top(builder.CreateZExt(is_zero, i64_type), Kind::Bool);
                break;
            }
            case OpCode::BitNot: {
                replace_top(builder.CreateNot(load(eval_depth - 1)), Kind::Int);
                break;
            }
            case OpCode::Shl: case OpCode::Shr: {
                eval_depth -= 2;
                Value* a = load(eval_depth);
                Value* b = load(eval_depth + 1);
                Value* amount = builder.CreateAnd(b, ConstantInt::get(i64_type, 63));
                Value* result = inst.op == OpCode::Shl ? builder.CreateShl(a, amount)
                                                      : builder.CreateAShr(a, amount);
                push(result, Kind::Int);
                break;
            }
            case OpCode::Eq: case OpCode::Ne: case OpCode::Lt:
            case OpCode::Le: case OpCode::Gt: case OpCode::Ge: {
                eval_depth -= 2;
                Kind right = meta[static_cast<size_t>(eval_depth + 1)].kind;
                Kind left = meta[static_cast<size_t>(eval_depth)].kind;
                Value* a = load(eval_depth);
                Value* b = load(eval_depth + 1);
                Value* condition = nullptr;
                if ((left == Kind::Box && right == Kind::Null) ||
                    (left == Kind::Null && right == Kind::Box)) {
                    // a null box is the integer 0
                    condition = builder.CreateICmp(
                        inst.op == OpCode::Eq ? CmpInst::ICMP_EQ : CmpInst::ICMP_NE, a, b);
                } else if ((left == Kind::Null || right == Kind::Null) &&
                    (inst.op == OpCode::Eq || inst.op == OpCode::Ne)) {
                    // null only equals null, even though it is stored as 0
                    bool equal = left == Kind::Null && right == Kind::Null;
                    if (inst.op == OpCode::Ne) {
                        equal = !equal;
                    }
                    condition = ConstantInt::get(builder.getInt1Ty(), equal ? 1 : 0);
                } else if (left == Kind::String && right == Kind::String) {
                    Value* compared = builder.CreateCall(strcmp_function, {
                        builder.CreateIntToPtr(a, PointerType::get(context, 0)),
                        builder.CreateIntToPtr(b, PointerType::get(context, 0))});
                    CmpInst::Predicate predicate =
                        inst.op == OpCode::Eq ? CmpInst::ICMP_EQ
                        : inst.op == OpCode::Ne ? CmpInst::ICMP_NE
                        : inst.op == OpCode::Lt ? CmpInst::ICMP_SLT
                        : inst.op == OpCode::Le ? CmpInst::ICMP_SLE
                        : inst.op == OpCode::Gt ? CmpInst::ICMP_SGT
                                                : CmpInst::ICMP_SGE;
                    condition = builder.CreateICmp(
                        predicate, compared, ConstantInt::get(Type::getInt32Ty(context), 0));
                } else if (left == Kind::Float || right == Kind::Float) {
                    Value* da = to_double_value(a, left);
                    Value* db = to_double_value(b, right);
                    CmpInst::Predicate predicate =
                        inst.op == OpCode::Eq ? CmpInst::FCMP_OEQ
                        : inst.op == OpCode::Ne ? CmpInst::FCMP_UNE
                        : inst.op == OpCode::Lt ? CmpInst::FCMP_OLT
                        : inst.op == OpCode::Le ? CmpInst::FCMP_OLE
                        : inst.op == OpCode::Gt ? CmpInst::FCMP_OGT
                                                : CmpInst::FCMP_OGE;
                    condition = builder.CreateFCmp(predicate, da, db);
                } else {
                    CmpInst::Predicate predicate =
                        inst.op == OpCode::Eq ? CmpInst::ICMP_EQ
                        : inst.op == OpCode::Ne ? CmpInst::ICMP_NE
                        : inst.op == OpCode::Lt ? CmpInst::ICMP_SLT
                        : inst.op == OpCode::Le ? CmpInst::ICMP_SLE
                        : inst.op == OpCode::Gt ? CmpInst::ICMP_SGT
                                                : CmpInst::ICMP_SGE;
                    condition = builder.CreateICmp(predicate, a, b);
                }
                push(builder.CreateZExt(condition, i64_type), Kind::Bool);
                break;
            }
            case OpCode::Jump:
            case OpCode::Loop: {
                if (!record_target(static_cast<size_t>(inst.operand))) {
                    return fail("inconsistent stack depth at a jump target");
                }
                builder.CreateBr(blocks[static_cast<size_t>(inst.operand)]);
                reachable = false;
                break;
            }
            case OpCode::JumpIfFalse:
            case OpCode::JumpIfTrue: {
                Kind condition_kind = pop_meta().kind;
                Value* condition = load(eval_depth);
                Value* nonzero = nullptr;
                if (condition_kind == Kind::Float) {
                    Value* as_double = builder.CreateBitCast(condition, double_type);
                    nonzero = builder.CreateFCmpUNE(
                        as_double, ConstantFP::get(double_type, 0.0));
                } else if (condition_kind == Kind::String) {
                    Value* pointer = builder.CreateIntToPtr(condition, PointerType::get(context, 0));
                    Value* first = builder.CreateLoad(builder.getInt8Ty(), pointer);
                    nonzero = builder.CreateICmpNE(first, builder.getInt8(0));
                } else {
                    nonzero = builder.CreateICmpNE(condition, ConstantInt::get(i64_type, 0));
                }
                if (!record_target(static_cast<size_t>(inst.operand))) {
                    return fail("inconsistent stack depth at a jump target");
                }
                BasicBlock* fallthrough = pc + 1 < proto.code.size() ? blocks[pc + 1] : blocks[pc];
                if (inst.op == OpCode::JumpIfFalse) {
                    builder.CreateCondBr(nonzero, fallthrough, blocks[static_cast<size_t>(inst.operand)]);
                } else {
                    builder.CreateCondBr(nonzero, blocks[static_cast<size_t>(inst.operand)], fallthrough);
                }
                break;
            }
            case OpCode::Call: {
                int arg_count = inst.operand;
                int callee_index = eval_depth - arg_count - 1;
                if (callee_index < 0) {
                    return fail("bad call");
                }
                if (meta[static_cast<size_t>(callee_index)].kind == Kind::Class) {
                    std::string class_name = meta[static_cast<size_t>(callee_index)].class_name;
                    if (class_has_constructor(class_name)) {
                        auto constructor = method_protos.find(class_name + "::constructor");
                        if (constructor == method_protos.end()) {
                            return fail("cannot find the constructor of class '" + class_name + "'");
                        }
                        int target = constructor->second;
                        const FunctionProto& callee_proto =
                            *program_chunk->functions[static_cast<size_t>(target)];
                        std::vector<Value*> call_args;
                        call_args.push_back(allocate_instance(class_name));
                        std::vector<Value*> marshalled =
                            marshal_args(callee_proto, callee_index, arg_count);
                        if (marshalled.empty()) {
                            return fail("cannot pass this value to a dynamically typed parameter");
                        }
                        call_args.insert(call_args.end(), marshalled.begin(), marshalled.end());
                        queue.push_back(target);
                        Function* callee = module->getFunction("fn_" + std::to_string(target));
                        if (!callee) {
                            return fail("internal: constructor was not declared");
                        }
                        Value* called = builder.CreateCall(callee, call_args);
                        // the constructor's own return value is the call's
                        // value; the VM does not substitute the instance
                        builder.CreateStore(called, temp(callee_index));
                        Meta constructed =
                            result_meta_for(callee_proto, callee_index, arg_count);
                        if (callee_proto.is_constructor) {
                            // a real constructor ends with `return this`
                            constructed.kind = Kind::Object;
                            constructed.class_name = class_name;
                        }
                        meta[static_cast<size_t>(callee_index)] = constructed;
                        eval_depth = callee_index + 1;
                        break;
                    }
                    // Name(...) without a user constructor fills the fields in
                    // declaration order (ancestors first), like the VM.
                    std::vector<std::string> layout = class_layout(class_name);
                    Value* instance = allocate_instance(class_name);
                    for (int index = 0; index < arg_count &&
                                        index < static_cast<int>(layout.size()); index++) {
                        builder.CreateStore(
                            load(callee_index + 1 + index),
                            builder.CreateGEP(
                                i64_type,
                                builder.CreateIntToPtr(instance, PointerType::get(context, 0)),
                                ConstantInt::get(i64_type, index)));
                    }
                    builder.CreateStore(instance, temp(callee_index));
                    meta[static_cast<size_t>(callee_index)] = Meta{};
                    meta[static_cast<size_t>(callee_index)].kind = Kind::Object;
                    meta[static_cast<size_t>(callee_index)].class_name = class_name;
                    eval_depth = callee_index + 1;
                    break;
                }
                if (meta[static_cast<size_t>(callee_index)].kind == Kind::Method) {
                    std::string key = meta[static_cast<size_t>(callee_index)].class_name + "::" +
                        meta[static_cast<size_t>(callee_index)].method_name;
                    auto found_method = method_protos.find(key);
                    if (found_method == method_protos.end()) {
                        return fail("unknown method '" + key + "'");
                    }
                    int target = found_method->second;
                    const FunctionProto& callee_proto =
                        *program_chunk->functions[static_cast<size_t>(target)];
                    std::vector<Value*> call_args;
                    // the receiver is the first parameter, like the VM's bound
                    // `this` (a static method gets the class token)
                    call_args.push_back(load(callee_index));
                    for (Value* argument : marshal_args(callee_proto, callee_index, arg_count)) {
                        call_args.push_back(argument);
                    }
                    queue.push_back(target);
                    Function* callee = module->getFunction("fn_" + std::to_string(target));
                    if (!callee) {
                        return fail("internal: method was not declared");
                    }
                    Value* called = builder.CreateCall(callee, call_args);
                    builder.CreateStore(called, temp(callee_index));
                    meta[static_cast<size_t>(callee_index)] =
                        result_meta_for(callee_proto, callee_index, arg_count);
                    eval_depth = callee_index + 1;
                    break;
                }
                if (meta[static_cast<size_t>(callee_index)].kind == Kind::Box) {
                    std::string method = meta[static_cast<size_t>(callee_index)].method_name;
                    // every implementation the box could hold
                    std::vector<int> candidates;
                    if (!method.empty()) {
                        for (const std::string& class_name : class_names) {
                            std::string owner = find_method_owner(class_name, method);
                            if (owner.empty()) {
                                continue;
                            }
                            auto found_proto = method_protos.find(owner + "::" + method);
                            if (found_proto != method_protos.end() &&
                                std::find(candidates.begin(), candidates.end(),
                                          found_proto->second) == candidates.end()) {
                                candidates.push_back(found_proto->second);
                            }
                        }
                    }
                    if (!method.empty() && candidates.empty()) {
                        // nothing implements it: the VM gives null
                        builder.CreateStore(ConstantInt::get(i64_type, 0), temp(callee_index));
                        meta[static_cast<size_t>(callee_index)] = Meta{};
                        meta[static_cast<size_t>(callee_index)].kind = Kind::Null;
                        eval_depth = callee_index + 1;
                        break;
                    }
                    Type* pointer_type = PointerType::get(context, 0);
                    Value* raw = load(callee_index);
                    BasicBlock* after = BasicBlock::Create(context, "dynamic_done", function);
                    BasicBlock* dispatch = BasicBlock::Create(context, "dynamic_call", function);
                    std::vector<std::pair<BasicBlock*, Value*>> incoming;
                    BasicBlock* null_end = builder.GetInsertBlock();
                    builder.CreateCondBr(
                        builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)), dispatch, after);
                    incoming.push_back({null_end, ConstantInt::get(i64_type, 0)});
                    builder.SetInsertPoint(dispatch);
                    Value* pointer = builder.CreateIntToPtr(raw, pointer_type);
                    Value* tag = builder.CreateLoad(i64_type, pointer);
                    Value* receiver = builder.CreateLoad(
                        i64_type,
                        builder.CreateGEP(i64_type, pointer, ConstantInt::get(i64_type, 1)));
                    Meta call_meta;
                    if (method.empty()) {
                        // a plain function value: the box payload is a record
                        // [thunk, captured frame] and the thunk has one
                        // uniform signature, so there are no per-function
                        // branches here
                        Value* record = builder.CreateIntToPtr(receiver, pointer_type);
                        Value* thunk_raw = builder.CreateLoad(i64_type, record);
                        Value* captured = builder.CreateLoad(
                            i64_type,
                            builder.CreateGEP(i64_type, record, ConstantInt::get(i64_type, 1)));
                        Value* thunk_pointer = builder.CreateIntToPtr(thunk_raw, pointer_type);
                        std::vector<Value*> thunk_args;
                        for (int index = 0; index < 8; index++) {
                            thunk_args.push_back(index < arg_count
                                ? load(callee_index + 1 + index)
                                : static_cast<Value*>(ConstantInt::get(i64_type, 0)));
                        }
                        thunk_args.push_back(ConstantInt::get(i64_type, arg_count));
                        thunk_args.push_back(captured);
                        FunctionType* thunk_type = FunctionType::get(
                            i64_type, std::vector<Type*>(10, i64_type), false);
                        Value* called = builder.CreateCall(thunk_type, thunk_pointer, thunk_args);
                        BasicBlock* call_end = builder.GetInsertBlock();
                        builder.CreateBr(after);
                        incoming.push_back({call_end, called});
                        int known_proto = meta[static_cast<size_t>(callee_index)].closure_proto;
                        if (known_proto >= 0) {
                            call_meta = result_meta_for(
                                *program_chunk->functions[static_cast<size_t>(known_proto)],
                                callee_index, arg_count);
                        }
                    } else {
                        bool first_candidate = true;
                        for (int candidate : candidates) {
                            const FunctionProto& candidate_proto =
                                *program_chunk->functions[static_cast<size_t>(candidate)];
                            BasicBlock* call_block = BasicBlock::Create(
                                context, "dynamic_impl_" + std::to_string(candidate), function);
                            BasicBlock* next = BasicBlock::Create(context, "dynamic_next", function);
                            builder.CreateCondBr(
                                builder.CreateICmpEQ(
                                    tag, ConstantInt::get(i64_type, 10000 + candidate)),
                                call_block, next);
                            builder.SetInsertPoint(call_block);
                            std::vector<Value*> call_args;
                            call_args.push_back(receiver);
                            std::vector<Value*> marshalled =
                                marshal_args(candidate_proto, callee_index, arg_count);
                            if (marshalled.empty()) {
                                return fail("cannot pass this value to a dynamically typed parameter");
                            }
                            call_args.insert(call_args.end(), marshalled.begin(), marshalled.end());
                            queue.push_back(candidate);
                            Function* callee =
                                module->getFunction("fn_" + std::to_string(candidate));
                            if (!callee) {
                                return fail("internal: dynamic method was not declared");
                            }
                            Value* called = builder.CreateCall(callee, call_args);
                            BasicBlock* call_end = builder.GetInsertBlock();
                            builder.CreateBr(after);
                            incoming.push_back({call_end, called});
                            Meta candidate_meta =
                                result_meta_for(candidate_proto, callee_index, arg_count);
                            if (first_candidate) {
                                call_meta = candidate_meta;
                                first_candidate = false;
                            } else if (call_meta.kind != candidate_meta.kind) {
                                call_meta = Meta{};
                            }
                            builder.SetInsertPoint(next);
                        }
                        BasicBlock* default_end = builder.GetInsertBlock();
                        builder.CreateBr(after);
                        incoming.push_back({default_end, ConstantInt::get(i64_type, 0)});
                    }
                    builder.SetInsertPoint(after);
                    PHINode* result_phi = builder.CreatePHI(
                        i64_type, static_cast<unsigned>(incoming.size()));
                    for (const auto& entry : incoming) {
                        result_phi->addIncoming(entry.second, entry.first);
                    }
                    builder.CreateStore(result_phi, temp(callee_index));
                    meta[static_cast<size_t>(callee_index)] = call_meta;
                    eval_depth = callee_index + 1;
                    break;
                }
                auto stored_name = function_names.find(static_cast<size_t>(callee_index));
                if (stored_name == function_names.end()) {
                    return fail("indirect calls are not supported (argc=" +
                                std::to_string(arg_count) + " callee=" +
                                std::to_string(callee_index) + " known=" +
                                std::to_string(function_names.size()) + ")");
                }
                const std::string& name = stored_name->second;
                bool is_println = name == "__writeln" || name == "std.io.println";
                bool is_print = name == "__write" || name == "std.io.print";
                if (is_println || is_print) {
                    // the raw primitives print only their first argument (the VM
                    // does); std.io.print/println join every argument
                    bool joins_arguments = name == "std.io.println" || name == "std.io.print";
                    int printed = joins_arguments ? arg_count : (arg_count > 0 ? 1 : 0);
                    for (int index = 0; index < printed; index++) {
                        Kind argument = meta[static_cast<size_t>(callee_index + 1 + index)].kind;
                        Value* raw = load(callee_index + 1 + index);
                        std::string suffix = index + 1 < printed ? " " : (is_println ? "\n" : "");
                        std::vector<Value*> call_args;
                        std::string format;
                        if (argument == Kind::Box) {
                            format = "%s" + suffix;
                            call_args.push_back(dynamic_text(raw));
                        } else if (argument == Kind::Float) {
                            format = "%.15g" + suffix;
                            call_args.push_back(builder.CreateBitCast(raw, double_type));
                        } else if (argument == Kind::String) {
                            format = "%s" + suffix;
                            call_args.push_back(raw);
                        } else if (argument == Kind::Bool) {
                            format = "%s" + suffix;
                            call_args.push_back(builder.CreateSelect(
                                builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)),
                                builder.CreateGlobalString("true"),
                                builder.CreateGlobalString("false")));
                        } else if (argument == Kind::Null) {
                            format = "%s" + suffix;
                            call_args.push_back(builder.CreateGlobalString("null"));
                        } else if (argument == Kind::Object) {
                            format = "%s" + suffix;
                            call_args.push_back(builder.CreateGlobalString(
                                "<Object " + meta[static_cast<size_t>(callee_index + 1 + index)].class_name + ">"));
                        } else {
                            bool unsigned_value =
                                meta[static_cast<size_t>(callee_index + 1 + index)].unsigned_value;
                            format = (unsigned_value ? "%llu" : "%lld") + suffix;
                            call_args.push_back(raw);
                        }
                        call_args.insert(call_args.begin(), builder.CreateGlobalString(format));
                        builder.CreateCall(printf_function, call_args);
                    }
                    if (is_println && arg_count == 0) {
                        builder.CreateCall(printf_function, {builder.CreateGlobalString("\n")});
                    }
                    builder.CreateStore(ConstantInt::get(i64_type, 0), temp(callee_index));
                    eval_depth = callee_index + 1;
                    meta[static_cast<size_t>(callee_index)].kind = Kind::Null;
                    break;
                }
                if (name == "__bind_extern") {
                    // the extern binding is resolved at compile time
                    builder.CreateStore(ConstantInt::get(i64_type, 0), temp(callee_index));
                    meta[static_cast<size_t>(callee_index)].kind = Kind::Null;
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name == "__byte_at") {
                    // the byte at an index of a string, -1 out of range
                    if (arg_count != 2) {
                        return fail("__byte_at needs two arguments");
                    }
                    Value* pointer = builder.CreateIntToPtr(load(callee_index + 1),
                                                            PointerType::get(context, 0));
                    Value* index_value = load(callee_index + 2);
                    Value* length = builder.CreateCall(strlen_function, {pointer});
                    Value* in_range = builder.CreateAnd(
                        builder.CreateICmpSGE(index_value, ConstantInt::get(i64_type, 0)),
                        builder.CreateICmpSLT(index_value, length));
                    BasicBlock* inside = BasicBlock::Create(context, "byte_inside", function);
                    BasicBlock* outside = BasicBlock::Create(context, "byte_outside", function);
                    BasicBlock* done = BasicBlock::Create(context, "byte_done", function);
                    builder.CreateCondBr(in_range, inside, outside);
                    builder.SetInsertPoint(inside);
                    Value* byte = builder.CreateSExt(
                        builder.CreateLoad(
                            Type::getInt8Ty(context),
                            builder.CreateGEP(Type::getInt8Ty(context), pointer, index_value)),
                        i64_type);
                    builder.CreateBr(done);
                    builder.SetInsertPoint(outside);
                    builder.CreateBr(done);
                    builder.SetInsertPoint(done);
                    PHINode* result = builder.CreatePHI(i64_type, 2, "byte_result");
                    result->addIncoming(byte, inside);
                    result->addIncoming(ConstantInt::get(i64_type, -1), outside);
                    builder.CreateStore(result, temp(callee_index));
                    meta[static_cast<size_t>(callee_index)] = Meta{};
                    meta[static_cast<size_t>(callee_index)].kind = Kind::Int;
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name.rfind("__peek_", 0) == 0 || name.rfind("__poke_", 0) == 0) {
                    // a raw load/store through base + offset, like the VM
                    bool is_poke = name.rfind("__poke_", 0) == 0;
                    std::string suffix = name.substr(7);
                    int wanted = is_poke ? 3 : 2;
                    if (arg_count != wanted) {
                        return fail(name + " needs " + std::to_string(wanted) + " arguments");
                    }
                    Value* base = builder.CreateIntToPtr(load(callee_index + 1),
                                                         PointerType::get(context, 0));
                    Value* offset = load(callee_index + 2);
                    Value* address = builder.CreateGEP(Type::getInt8Ty(context), base, offset);
                    Type* value_type = suffix == "f64" ? double_type
                                     : suffix == "f32" ? Type::getFloatTy(context)
                                     : suffix == "i64" ? i64_type
                                                       : Type::getInt32Ty(context);
                    if (is_poke) {
                        Value* stored = load(callee_index + 3);
                        Kind value_kind = meta[static_cast<size_t>(callee_index + 3)].kind;
                        if (suffix == "f64") {
                            stored = value_kind == Kind::Float
                                ? builder.CreateBitCast(stored, double_type)
                                : builder.CreateSIToFP(stored, double_type);
                        } else if (suffix == "f32") {
                            stored = value_kind == Kind::Float
                                ? builder.CreateBitCast(stored, double_type)
                                : builder.CreateSIToFP(stored, double_type);
                            stored = builder.CreateFPTrunc(stored, value_type);
                        } else if (suffix == "i32") {
                            stored = builder.CreateTrunc(stored, value_type);
                        }
                        builder.CreateStore(stored, address);
                        builder.CreateStore(ConstantInt::get(i64_type, 0), temp(callee_index));
                        meta[static_cast<size_t>(callee_index)] = Meta{};
                        meta[static_cast<size_t>(callee_index)].kind = Kind::Null;
                    } else {
                        Value* loaded = builder.CreateLoad(value_type, address);
                        Meta result_meta;
                        if (suffix == "i32") {
                            loaded = builder.CreateSExt(loaded, i64_type);
                            result_meta.kind = Kind::Int;
                        } else if (suffix == "f64") {
                            loaded = builder.CreateBitCast(loaded, i64_type);
                            result_meta.kind = Kind::Float;
                        } else if (suffix == "f32") {
                            loaded = builder.CreateBitCast(
                                builder.CreateFPExt(loaded, double_type), i64_type);
                            result_meta.kind = Kind::Float;
                        } else {
                            result_meta.kind = Kind::Int;
                        }
                        builder.CreateStore(loaded, temp(callee_index));
                        meta[static_cast<size_t>(callee_index)] = result_meta;
                    }
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name == "__new_array") {
                    if (arg_count != 1) {
                        return fail("__new_array needs one argument");
                    }
                    Value* count_value = load(callee_index + 1);
                    Value* memory = builder.CreateCall(
                        malloc_function,
                        {builder.CreateMul(
                            builder.CreateAdd(count_value, ConstantInt::get(i64_type, 2)),
                            ConstantInt::get(i64_type, 8))});
                    builder.CreateStore(
                        count_value,
                        builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 0)));
                    builder.CreateStore(
                        count_value,
                        builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 1)));
                    Value* zero = ConstantInt::get(i64_type, 0);
                    BasicBlock* loop = BasicBlock::Create(context, "array_loop", function);
                    BasicBlock* done = BasicBlock::Create(context, "array_done", function);
                    BasicBlock* before = builder.GetInsertBlock();
                    builder.CreateBr(loop);
                    builder.SetInsertPoint(loop);
                    PHINode* index = builder.CreatePHI(i64_type, 2);
                    index->addIncoming(zero, before);
                    builder.CreateStore(
                        zero,
                        builder.CreateGEP(i64_type, memory,
                                         builder.CreateAdd(index, ConstantInt::get(i64_type, 2))));
                    Value* next = builder.CreateAdd(index, ConstantInt::get(i64_type, 1));
                    index->addIncoming(next, loop);
                    builder.CreateCondBr(builder.CreateICmpSGE(next, count_value), done, loop);
                    builder.SetInsertPoint(done);
                    builder.CreateStore(builder.CreatePtrToInt(memory, i64_type), temp(callee_index));
                    meta[static_cast<size_t>(callee_index)] = Meta{};
                    meta[static_cast<size_t>(callee_index)].kind = Kind::Array;
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name == "__alloc" || name == "__free") {
                    if (arg_count != 1) {
                        return fail(name + " needs one argument");
                    }
                    if (name == "__alloc") {
                        Value* memory = builder.CreateCall(malloc_function, {load(callee_index + 1)});
                        builder.CreateStore(builder.CreatePtrToInt(memory, i64_type), temp(callee_index));
                        meta[static_cast<size_t>(callee_index)] = Meta{};
                    } else {
                        Function* free_function = module->getFunction("free");
                        if (!free_function) {
                            free_function = Function::Create(
                                FunctionType::get(Type::getVoidTy(context),
                                                  {PointerType::get(context, 0)}, false),
                                Function::ExternalLinkage, "free", module.get());
                        }
                        builder.CreateCall(free_function, {builder.CreateIntToPtr(
                            load(callee_index + 1), PointerType::get(context, 0))});
                        builder.CreateStore(ConstantInt::get(i64_type, 0), temp(callee_index));
                        meta[static_cast<size_t>(callee_index)].kind = Kind::Null;
                    }
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name == "__cstr") {
                    if (arg_count != 1) {
                        return fail("__cstr needs one argument");
                    }
                    builder.CreateStore(load(callee_index + 1), temp(callee_index));
                    meta[static_cast<size_t>(callee_index)].kind = Kind::String;
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name == "__type") {
                    if (arg_count != 1) {
                        return fail("__type needs one argument");
                    }
                    Kind argument = meta[static_cast<size_t>(callee_index + 1)].kind;
                    if (argument == Kind::Box) {
                        // a tagged box: switch on its tag
                        Type* pointer_type = PointerType::get(context, 0);
                        Value* raw = load(callee_index + 1);
                        BasicBlock* before = builder.GetInsertBlock();
                        BasicBlock* loaded = BasicBlock::Create(context, "type_load", function);
                        BasicBlock* done = BasicBlock::Create(context, "type_done", function);
                        builder.CreateCondBr(
                            builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)),
                            loaded, done);
                        builder.SetInsertPoint(loaded);
                        Value* tag = builder.CreateLoad(
                            i64_type, builder.CreateIntToPtr(raw, pointer_type));
                        BasicBlock* loaded_end = builder.GetInsertBlock();
                        builder.CreateBr(done);
                        builder.SetInsertPoint(done);
                        PHINode* tag_phi = builder.CreatePHI(i64_type, 2);
                        tag_phi->addIncoming(ConstantInt::get(i64_type, 0), before);
                        tag_phi->addIncoming(tag, loaded_end);
                        Value* text = builder.CreateGlobalString("null");
                        auto choose = [&](Value* condition, const std::string& name) {
                            text = builder.CreateSelect(
                                condition, builder.CreateGlobalString(name), text);
                        };
                        choose(builder.CreateICmpEQ(tag_phi, ConstantInt::get(i64_type, 1)), "bool");
                        choose(builder.CreateICmpEQ(tag_phi, ConstantInt::get(i64_type, 2)), "int");
                        choose(builder.CreateICmpEQ(tag_phi, ConstantInt::get(i64_type, 3)), "float");
                        choose(builder.CreateICmpEQ(tag_phi, ConstantInt::get(i64_type, 4)), "string");
                        choose(builder.CreateICmpEQ(tag_phi, ConstantInt::get(i64_type, 5)), "array");
                        choose(builder.CreateICmpEQ(tag_phi, ConstantInt::get(i64_type, 6)), "class");
                        choose(builder.CreateICmpEQ(tag_phi, ConstantInt::get(i64_type, 7)), "function");
                        choose(builder.CreateAnd(
                                   builder.CreateICmpSGE(tag_phi, ConstantInt::get(i64_type, 100)),
                                   builder.CreateICmpSLT(tag_phi, ConstantInt::get(i64_type, 10000))),
                               "object");
                        choose(builder.CreateICmpSGE(tag_phi, ConstantInt::get(i64_type, 10000)),
                               "function");
                        builder.CreateStore(builder.CreatePtrToInt(text, i64_type),
                                            temp(callee_index));
                        meta[static_cast<size_t>(callee_index)].kind = Kind::String;
                        eval_depth = callee_index + 1;
                        break;
                    }
                    std::string type_name;
                    switch (argument) {
                        case Kind::Null: type_name = "null"; break;
                        case Kind::Bool: type_name = "bool"; break;
                        case Kind::Float: type_name = "float"; break;
                        case Kind::String: type_name = "string"; break;
                        case Kind::Array:
                        case Kind::StringArray: type_name = "array"; break;
                        case Kind::Object: type_name = "object"; break;
                        case Kind::Class: type_name = "class"; break;
                        case Kind::Method: type_name = "function"; break;
                        default:
                            if (meta[static_cast<size_t>(callee_index + 1)].dynamic) {
                                // an `any` may hold any kind at run time
                                return fail("__type of a dynamically typed value is not supported");
                            }
                            type_name = "int";
                            break;
                    }
                    builder.CreateStore(
                        builder.CreatePtrToInt(builder.CreateGlobalString(type_name), i64_type),
                        temp(callee_index));
                    meta[static_cast<size_t>(callee_index)].kind = Kind::String;
                    eval_depth = callee_index + 1;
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
                    Value* text = builder.CreateGlobalString(platform);
                    builder.CreateStore(builder.CreatePtrToInt(text, i64_type), temp(callee_index));
                    meta[static_cast<size_t>(callee_index)].kind = Kind::String;
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name == "__pow" || name == "__sin" || name == "__cos" ||
                    name == "__log" || name == "__exp" || name == "__tan") {
                    std::string symbol = name.substr(2);
                    bool binary = name == "__pow";
                    if (arg_count != (binary ? 2 : 1)) {
                        return fail(name + " got the wrong number of arguments");
                    }
                    Function* declared = module->getFunction(symbol);
                    if (!declared) {
                        declared = Function::Create(
                            FunctionType::get(double_type, binary
                                                  ? std::vector<Type*>{double_type, double_type}
                                                  : std::vector<Type*>{double_type},
                                              false),
                            Function::ExternalLinkage, symbol, module.get());
                    }
                    std::vector<Value*> math_args;
                    for (int index = 0; index < arg_count; index++) {
                        Value* raw = load(callee_index + 1 + index);
                        math_args.push_back(to_double_value(
                            raw, meta[static_cast<size_t>(callee_index + 1 + index)].kind));
                    }
                    Value* result = builder.CreateCall(declared, math_args);
                    builder.CreateStore(builder.CreateBitCast(result, i64_type), temp(callee_index));
                    meta[static_cast<size_t>(callee_index)].kind = Kind::Float;
                    eval_depth = callee_index + 1;
                    break;
                }
                if (name == "syscall") {
                    if (arg_count < 1) {
                        return fail("syscall needs a number");
                    }
                    Meta& number_meta = meta[static_cast<size_t>(callee_index + 1)];
                    if (!number_meta.is_constant) {
                        return fail("the syscall number must be a constant in the native backend");
                    }
                    long long number = number_meta.constant_value;
                    int supplied = arg_count - 1;
                    Type* i32_type = Type::getInt32Ty(context);
                    Type* pointer_type = PointerType::get(context, 0);
                    auto argument = [&](int index) -> Value* {
                        return index < supplied
                            ? static_cast<Value*>(load(callee_index + 2 + index))
                            : static_cast<Value*>(ConstantInt::get(i64_type, 0));
                    };
                    auto to_pointer = [&](Value* value) {
                        return builder.CreateIntToPtr(value, pointer_type);
                    };
                    auto to_i32 = [&](Value* value) {
                        return builder.CreateTrunc(value, i32_type);
                    };
                    auto declare = [&](const std::string& symbol, Type* result,
                                       std::vector<Type*> params) -> Function* {
                        Function* existing = module->getFunction(symbol);
                        if (existing) {
                            return existing;
                        }
                        return Function::Create(FunctionType::get(result, params, false),
                                                Function::ExternalLinkage, symbol, module.get());
                    };
                    Function* callee = nullptr;
                    Value* call_result = nullptr;
                    Kind result_kind = Kind::Int;
#ifdef _WIN32
                    switch (number) {
                        case 0:
                        case 1: {
                            const char* symbol = number == 0 ? "_read" : "_write";
                            callee = declare(symbol, i32_type, {i32_type, pointer_type, i32_type});
                            call_result = builder.CreateCall(
                                callee, {to_i32(argument(0)), to_pointer(argument(1)),
                                         to_i32(argument(2))});
                            break;
                        }
                        case 2: {
                            callee = declare("_open", i32_type, {pointer_type, i32_type, i32_type});
                            Value* flags = supplied >= 2 ? argument(1) : ConstantInt::get(i64_type, 0);
                            Value* mode = supplied >= 3 ? argument(2) : ConstantInt::get(i64_type, 420);
                            call_result = builder.CreateCall(
                                callee, {to_pointer(argument(0)), to_i32(flags), to_i32(mode)});
                            break;
                        }
                        case 3:
                            callee = declare("_close", i32_type, {i32_type});
                            call_result = builder.CreateCall(callee, {to_i32(argument(0))});
                            break;
                        case 4:
                            callee = declare("_lseeki64", i64_type, {i32_type, i64_type, i32_type});
                            call_result = builder.CreateCall(
                                callee, {to_i32(argument(0)), argument(1), to_i32(argument(2))});
                            break;
                        case 5:
                            callee = declare("_unlink", i32_type, {pointer_type});
                            call_result = builder.CreateCall(callee, {to_pointer(argument(0))});
                            break;
                        case 6:
                            callee = declare("_access", i32_type, {pointer_type, i32_type});
                            call_result = builder.CreateCall(
                                callee, {to_pointer(argument(0)), to_i32(argument(1))});
                            break;
                        case 7:
                            callee = declare("_getcwd", pointer_type, {pointer_type, i32_type});
                            call_result = builder.CreateCall(
                                callee, {to_pointer(argument(0)), to_i32(argument(1))});
                            break;
                        case 8:
                            callee = declare("exit", Type::getVoidTy(context), {i32_type});
                            builder.CreateCall(callee, {to_i32(argument(0))});
                            call_result = ConstantInt::get(i64_type, 0);
                            result_kind = Kind::Null;
                            break;
                        default:
                            return fail("unknown syscall number " + std::to_string(number));
                    }
#else
                    switch (number) {
                        case 0:
                        case 1: {
                            const char* symbol = number == 0 ? "read" : "write";
                            callee = declare(symbol, i64_type, {i32_type, pointer_type, i64_type});
                            call_result = builder.CreateCall(
                                callee, {to_i32(argument(0)), to_pointer(argument(1)),
                                         argument(2)});
                            break;
                        }
                        case 2: {
                            callee = declare("open", i32_type, {pointer_type, i32_type, i32_type});
                            Value* flags = supplied >= 2 ? argument(1) : ConstantInt::get(i64_type, 0);
                            Value* mode = supplied >= 3 ? argument(2) : ConstantInt::get(i64_type, 420);
                            call_result = builder.CreateCall(
                                callee, {to_pointer(argument(0)), to_i32(flags), to_i32(mode)});
                            break;
                        }
                        case 3:
                            callee = declare("close", i32_type, {i32_type});
                            call_result = builder.CreateCall(callee, {to_i32(argument(0))});
                            break;
                        case 4:
                            callee = declare("lseek", i64_type, {i32_type, i64_type, i32_type});
                            call_result = builder.CreateCall(
                                callee, {to_i32(argument(0)), argument(1), to_i32(argument(2))});
                            break;
                        case 5:
                            callee = declare("unlink", i32_type, {pointer_type});
                            call_result = builder.CreateCall(callee, {to_pointer(argument(0))});
                            break;
                        case 6:
                            callee = declare("access", i32_type, {pointer_type, i32_type});
                            call_result = builder.CreateCall(
                                callee, {to_pointer(argument(0)), to_i32(argument(1))});
                            break;
                        case 7:
                            callee = declare("getcwd", pointer_type, {pointer_type, i64_type});
                            call_result = builder.CreateCall(
                                callee, {to_pointer(argument(0)), argument(1)});
                            break;
                        case 8:
                            callee = declare("exit", Type::getVoidTy(context), {i32_type});
                            builder.CreateCall(callee, {to_i32(argument(0))});
                            call_result = ConstantInt::get(i64_type, 0);
                            result_kind = Kind::Null;
                            break;
                        default:
                            return fail("unknown syscall number " + std::to_string(number));
                    }
#endif
                    if (!callee) {
                        return fail("cannot declare the syscall target");
                    }
                    Type* callee_result = callee->getReturnType();
                    if (callee_result->isPointerTy()) {
                        call_result = builder.CreatePtrToInt(call_result, i64_type);
                    } else if (callee_result->isIntegerTy() && !callee_result->isIntegerTy(64)) {
                        call_result = builder.CreateSExt(call_result, i64_type);
                    }
                    builder.CreateStore(call_result, temp(callee_index));
                    Meta result_meta;
                    result_meta.kind = result_kind;
                    meta[static_cast<size_t>(callee_index)] = result_meta;
                    eval_depth = callee_index + 1;
                    break;
                }
                auto external = extern_signatures.find(name);
                if (external != extern_signatures.end()) {
                    Function* declared = declare_extern(name);
                    if (!declared) {
                        for (const ExternType& parameter : external->second.params) {
                            if (parameter.kind == ExternType::Kind::Struct) {
                                return fail("struct-by-value arguments to external functions are not supported yet ('" +
                                            name + "')");
                            }
                        }
                        if (external->second.result.kind == ExternType::Kind::Struct) {
                            return fail("struct returns from external functions are not supported yet ('" +
                                        name + "')");
                        }
                        return fail("cannot declare external function '" + name + "'");
                    }
                    std::vector<Value*> call_args;
                    const ExternSignature& signature = external->second;
                    bool return_by_pointer = microsoft_abi &&
                        signature.result.kind == ExternType::Kind::Struct &&
                        signature.result.size() > 8;
                    AllocaInst* sret_buffer = nullptr;
                    if (return_by_pointer) {
                        // the hidden first argument, where the callee writes
                        sret_buffer = entry_builder.CreateAlloca(
                            extern_type(signature.result), nullptr, "sret");
                        call_args.push_back(sret_buffer);
                    }
                    int extern_total = std::max<int>(arg_count, static_cast<int>(external->second.params.size()));
                    for (int index = 0; index < extern_total; index++) {
                        ExternType type;
                        if (index < static_cast<int>(external->second.params.size())) {
                            type = external->second.params[static_cast<size_t>(index)];
                        }
                        Value* raw = index < arg_count
                            ? load(callee_index + 1 + index)
                            : static_cast<Value*>(ConstantInt::get(i64_type, 0));
                        switch (type.kind) {
                            case ExternType::Kind::Float: {
                                Value* as_double = builder.CreateBitCast(raw, double_type);
                                call_args.push_back(type.bits == 32
                                    ? builder.CreateFPTrunc(as_double, Type::getFloatTy(context))
                                    : as_double);
                                break;
                            }
                            case ExternType::Kind::Bool:
                                call_args.push_back(builder.CreateTrunc(raw, Type::getInt8Ty(context)));
                                break;
                            case ExternType::Kind::Int: {
                                int bits = std::min(std::max(type.bits, 8), 64);
                                call_args.push_back(builder.CreateTrunc(
                                    raw, Type::getIntNTy(context, static_cast<unsigned>(bits))));
                                break;
                            }
                            case ExternType::Kind::Struct: {
                                std::string class_name;
                                if (index < arg_count &&
                                    meta[static_cast<size_t>(callee_index + 1 + index)].kind ==
                                        Kind::Object) {
                                    class_name = meta[static_cast<size_t>(
                                        callee_index + 1 + index)].class_name;
                                }
                                if (class_name.empty()) {
                                    const ClassInfo* klass = find_class(type.name);
                                    if (klass) {
                                        class_name = klass->name;
                                    }
                                }
                                Value* packed = pack_extern(type, raw, class_name);
                                if (!microsoft_abi) {
                                    call_args.push_back(packed);
                                } else if (type.size() > 8) {
                                    // larger structs travel by reference: the
                                    // caller's copy is the argument
                                    AllocaInst* buffer = entry_builder.CreateAlloca(
                                        packed->getType(), nullptr, "struct_arg");
                                    builder.CreateStore(packed, buffer);
                                    call_args.push_back(buffer);
                                } else {
                                    // 8 bytes or less is one integer register
                                    AllocaInst* buffer = entry_builder.CreateAlloca(
                                        i64_type, nullptr, "struct_arg");
                                    builder.CreateStore(ConstantInt::get(i64_type, 0), buffer);
                                    builder.CreateStore(packed, buffer);
                                    call_args.push_back(builder.CreateLoad(i64_type, buffer));
                                }
                                break;
                            }
                            default:
                                call_args.push_back(builder.CreateIntToPtr(
                                    raw, PointerType::get(context, 0)));
                                break;
                        }
                    }
                    Value* called = builder.CreateCall(declared, call_args);
                    Value* result = ConstantInt::get(i64_type, 0);
                    Kind result_kind = Kind::Int;
                    std::string result_class;
                    const ExternType& returned = external->second.result;
                    if (returned.kind == ExternType::Kind::Float) {
                        Value* as_double = called;
                        if (returned.bits == 32) {
                            as_double = builder.CreateFPExt(called, double_type);
                        }
                        result = builder.CreateBitCast(as_double, i64_type);
                        result_kind = Kind::Float;
                    } else if (returned.kind == ExternType::Kind::Bool) {
                        result = builder.CreateZExt(called, i64_type);
                        result_kind = Kind::Bool;
                    } else if (returned.kind == ExternType::Kind::Int) {
                        result = builder.CreateSExt(called, i64_type);
                    } else if (returned.kind == ExternType::Kind::String ||
                               returned.kind == ExternType::Kind::Pointer) {
                        result = builder.CreatePtrToInt(called, i64_type);
                        result_kind = returned.kind == ExternType::Kind::String
                            ? Kind::String : Kind::Int;
                    } else if (returned.kind == ExternType::Kind::Void) {
                        result_kind = Kind::Null;
                    } else if (returned.kind == ExternType::Kind::Struct) {
                        Value* aggregate = called;
                        if (microsoft_abi) {
                            if (return_by_pointer) {
                                aggregate = builder.CreateLoad(
                                    extern_type(returned), sret_buffer);
                            } else {
                                // the callee wrote the bytes into rax
                                AllocaInst* buffer = entry_builder.CreateAlloca(
                                    i64_type, nullptr, "struct_ret");
                                builder.CreateStore(called, buffer);
                                aggregate = builder.CreateLoad(extern_type(returned), buffer);
                            }
                        }
                        result = unpack_extern(returned, aggregate, "");
                        if (!result) {
                            return fail("cannot build struct '" + returned.name +
                                        "': the class is not defined");
                        }
                        result_kind = Kind::Object;
                        const ClassInfo* klass = find_class(returned.name);
                        result_class = klass ? klass->name : returned.name;
                    }
                    builder.CreateStore(result, temp(callee_index));
                    meta[static_cast<size_t>(callee_index)].kind = result_kind;
                    meta[static_cast<size_t>(callee_index)].class_name = result_class;
                    eval_depth = callee_index + 1;
                    break;
                }
                auto target = function_indices.find(name);
                if (target == function_indices.end()) {
                    return fail("unknown function '" + name + "'");
                }
                std::vector<Value*> call_args;
                const FunctionProto& callee_proto =
                    *program_chunk->functions[static_cast<size_t>(target->second)];
                size_t parameter_count = callee_proto.params.size();
                for (size_t index = 0; index < parameter_count; index++) {
                    if (callee_proto.variadic_index >= 0 &&
                        static_cast<int>(index) == callee_proto.variadic_index) {
                        // the variadic slot collects the remaining arguments;
                        // an `any...` pack boxes each element
                        int extra = arg_count - static_cast<int>(index);
                        bool box_elements = index < callee_proto.param_types.size() &&
                            base_type_name(callee_proto.param_types[index]) == "any";
                        Value* packed = pack_array(
                            callee_index + 1 + static_cast<int>(index), extra > 0 ? extra : 0,
                            box_elements);
                        if (!packed) {
                            return fail("cannot pass this value to a dynamically typed parameter");
                        }
                        call_args.push_back(packed);
                        continue;
                    }
                    if (index >= static_cast<size_t>(arg_count)) {
                        call_args.push_back(ConstantInt::get(i64_type, 0));
                        continue;
                    }
                    int slot = callee_index + 1 + static_cast<int>(index);
                    Value* raw = load(slot);
                    // an `any` destination takes the value as it is (boxed
                    // below); otherwise match the VM's parameter binding:
                    // a float destination converts an integer and vice versa
                    bool dynamic_destination = index < callee_proto.param_types.size() &&
                        base_type_name(callee_proto.param_types[index]) == "any" &&
                        !is_aggregate_type(callee_proto.param_types[index]);
                    Kind wanted = index < callee_proto.param_types.size()
                        ? kind_of_declared_type(callee_proto.param_types[index])
                        : Kind::Int;
                    Kind argument = meta[static_cast<size_t>(slot)].kind;
                    // a bare type parameter has no static kind, so a float would
                    // be truncated to an integer - reject instead of miscompiling
                    std::string generic = index < callee_proto.param_types.size()
                        ? base_type_name(callee_proto.param_types[index])
                        : "";
                    bool generic_destination = generic.size() == 1 &&
                        std::isupper(static_cast<unsigned char>(generic[0])) &&
                        !find_class(generic);
                    if (generic_destination && argument == Kind::Float) {
                        return fail("a float argument to the generic parameter '" + generic +
                                    "' is not supported by the native backend (it has no "
                                    "static type); use an explicitly typed f64 function "
                                    "(std::math::fmin/fmax)");
                    }
                    if (!dynamic_destination) {
                        if (wanted == Kind::Float && argument != Kind::Float) {
                            raw = builder.CreateBitCast(
                                builder.CreateSIToFP(raw, double_type), i64_type);
                        } else if (wanted != Kind::Float && argument == Kind::Float) {
                            raw = builder.CreateFPToSI(
                                builder.CreateBitCast(raw, double_type), i64_type);
                        }
                    }
                    // an `any` destination gets a tagged box
                    if (dynamic_destination) {
                        Value* boxed = box_value(raw, meta[static_cast<size_t>(slot)]);
                        if (!boxed) {
                            return fail("cannot pass this value to a dynamically typed parameter");
                        }
                        raw = boxed;
                    }
                    // a function type takes a boxed function value
                    if (index < callee_proto.param_types.size() &&
                        callee_proto.param_types[index].compare(0, 3, "fn(") == 0 &&
                        meta[static_cast<size_t>(slot)].kind != Kind::Box) {
                        Value* boxed = box_function(slot);
                        if (!boxed) {
                            return fail("expected a function value for parameter " +
                                        std::to_string(index) + " of '" + name + "'");
                        }
                        raw = boxed;
                    }
                    call_args.push_back(raw);
                }
                call_args.push_back(ConstantInt::get(i64_type, arg_count));
                queue.push_back(target->second);
                Function* callee = module->getFunction("fn_" + std::to_string(target->second));
                if (!callee) {
                    return fail("internal: callee was not declared");
                }
                Value* called = builder.CreateCall(callee, call_args);
                builder.CreateStore(called, temp(callee_index));
                meta[static_cast<size_t>(callee_index)] =
                    result_meta_for(callee_proto, callee_index, arg_count);
                eval_depth = callee_index + 1;
                break;
            }
            case OpCode::MakeArray: {
                int count = inst.operand;
                int base = eval_depth - count;
                if (base < 0) {
                    return fail("bad array literal");
                }
                Value* memory = builder.CreateCall(
                    malloc_function,
                    {ConstantInt::get(i64_type, static_cast<long long>((count + 2) * 8))});
                builder.CreateStore(ConstantInt::get(i64_type, count),
                                    builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 0)));
                builder.CreateStore(ConstantInt::get(i64_type, count),
                                    builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 1)));
                for (int index = 0; index < count; index++) {
                    builder.CreateStore(
                        load(base + index),
                        builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, index + 2)));
                }
                std::string element_class;
                Kind element_kind = Kind::Int;
                bool uniform = count > 0;
                for (int index = 0; index < count; index++) {
                    const Meta& element = meta[static_cast<size_t>(base + index)];
                    if (element.kind == Kind::Object) {
                        if (index > 0 && element_kind != Kind::Object) {
                            uniform = false;
                            break;
                        }
                        if (!element_class.empty() && element.class_name != element_class) {
                            uniform = false;
                            break;
                        }
                        element_class = element.class_name;
                        element_kind = Kind::Object;
                    } else if (element.kind == Kind::String || element.kind == Kind::Float ||
                               element.kind == Kind::Bool) {
                        if (index > 0 && element.kind != element_kind) {
                            uniform = false;
                            break;
                        }
                        element_kind = element.kind;
                    } else {
                        uniform = false;
                        break;
                    }
                }
                builder.CreateStore(builder.CreatePtrToInt(memory, i64_type), temp(base));
                meta[static_cast<size_t>(base)] = Meta{};
                meta[static_cast<size_t>(base)].kind = Kind::Array;
                // a uniform literal remembers its element shape
                if (uniform) {
                    if (element_kind == Kind::Object && !element_class.empty()) {
                        meta[static_cast<size_t>(base)].class_name = element_class + "[]";
                    } else if (element_kind == Kind::String) {
                        meta[static_cast<size_t>(base)].class_name = kStringElement;
                    } else if (element_kind == Kind::Float) {
                        meta[static_cast<size_t>(base)].class_name = kFloatElement;
                    } else if (element_kind == Kind::Bool) {
                        meta[static_cast<size_t>(base)].class_name = kBoolElement;
                    }
                }
                eval_depth = base + 1;
                break;
            }
            case OpCode::MakeRange: {
                // [low..high] inclusive, counting down when low > high (the
                // VM's range is reversible), stored as the MakeArray block
                eval_depth -= 2;
                Value* low = load(eval_depth);
                Value* high = load(eval_depth + 1);
                Value* one = ConstantInt::get(i64_type, 1);
                Value* two = ConstantInt::get(i64_type, 2);
                Value* ascending = builder.CreateICmpSGE(high, low);
                Value* distance = builder.CreateSelect(
                    ascending, builder.CreateSub(high, low), builder.CreateSub(low, high));
                Value* count = builder.CreateAdd(distance, one);
                Value* step = builder.CreateSelect(ascending, one, ConstantInt::get(i64_type, -1));
                Value* memory = builder.CreateCall(
                    malloc_function,
                    {builder.CreateMul(builder.CreateAdd(count, two),
                                       ConstantInt::get(i64_type, 8))});
                builder.CreateStore(count,
                                    builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 0)));
                builder.CreateStore(count,
                                    builder.CreateGEP(i64_type, memory, ConstantInt::get(i64_type, 1)));
                Value* counter = builder.CreateAlloca(i64_type);
                builder.CreateStore(ConstantInt::get(i64_type, 0), counter);
                BasicBlock* range_check = BasicBlock::Create(context, "range_check", function);
                BasicBlock* range_body = BasicBlock::Create(context, "range_body", function);
                BasicBlock* range_done = BasicBlock::Create(context, "range_done", function);
                builder.CreateBr(range_check);
                builder.SetInsertPoint(range_check);
                Value* index = builder.CreateLoad(i64_type, counter);
                builder.CreateCondBr(builder.CreateICmpSLT(index, count), range_body, range_done);
                builder.SetInsertPoint(range_body);
                builder.CreateStore(
                    builder.CreateAdd(low, builder.CreateMul(index, step)),
                    builder.CreateGEP(i64_type, memory, builder.CreateAdd(index, two)));
                builder.CreateStore(builder.CreateAdd(index, one), counter);
                builder.CreateBr(range_check);
                builder.SetInsertPoint(range_done);
                builder.CreateStore(builder.CreatePtrToInt(memory, i64_type), temp(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = Meta{};
                meta[static_cast<size_t>(eval_depth)].kind = Kind::Array;
                eval_depth++;
                break;
            }
            case OpCode::GetIndex: {
                eval_depth -= 2;
                Kind source_kind = meta[static_cast<size_t>(eval_depth)].kind;
                if (source_kind == Kind::String) {
                    // a string indexes as a one-character string; out of
                    // range gives "" (the VM gives null)
                    Type* i8_type = Type::getInt8Ty(context);
                    Value* pointer = builder.CreateIntToPtr(
                        load(eval_depth), PointerType::get(context, 0));
                    Value* index_value = load(eval_depth + 1);
                    Value* zero = ConstantInt::get(i64_type, 0);
                    Value* length = builder.CreateCall(strlen_function, {pointer});
                    Value* adjusted = builder.CreateAdd(
                        index_value,
                        builder.CreateSelect(builder.CreateICmpSLT(index_value, zero),
                                             length, zero));
                    Value* in_range = builder.CreateAnd(
                        builder.CreateICmpSGE(adjusted, zero),
                        builder.CreateICmpSLT(adjusted, length));
                    Value* safe = builder.CreateSelect(in_range, adjusted, zero);
                    Value* byte = builder.CreateLoad(
                        i8_type, builder.CreateGEP(i8_type, pointer, safe));
                    Value* memory = builder.CreateCall(
                        malloc_function, {ConstantInt::get(i64_type, 2)});
                    builder.CreateStore(
                        builder.CreateSelect(in_range, byte, ConstantInt::get(i8_type, 0)),
                        memory);
                    builder.CreateStore(ConstantInt::get(i8_type, 0),
                                        builder.CreateGEP(i8_type, memory,
                                                          ConstantInt::get(i64_type, 1)));
                    builder.CreateStore(builder.CreatePtrToInt(memory, i64_type),
                                        temp(eval_depth));
                    meta[static_cast<size_t>(eval_depth)].kind = Kind::String;
                    eval_depth++;
                    break;
                }
                Value* array = builder.CreateIntToPtr(load(eval_depth), PointerType::get(context, 0));
                Value* index_value = load(eval_depth + 1);
                Value* count = builder.CreateLoad(
                    i64_type, builder.CreateGEP(i64_type, array, ConstantInt::get(i64_type, 0)));
                Value* adjusted = builder.CreateAdd(
                    index_value,
                    builder.CreateSelect(
                        builder.CreateICmpSLT(index_value, ConstantInt::get(i64_type, 0)),
                        count, ConstantInt::get(i64_type, 0)));
                Value* in_range = builder.CreateAnd(
                    builder.CreateICmpSGE(adjusted, ConstantInt::get(i64_type, 0)),
                    builder.CreateICmpSLT(adjusted, count));
                BasicBlock* inside = BasicBlock::Create(context, "index_inside", function);
                BasicBlock* outside = BasicBlock::Create(context, "index_outside", function);
                BasicBlock* done = BasicBlock::Create(context, "index_done", function);
                builder.CreateCondBr(in_range, inside, outside);
                builder.SetInsertPoint(inside);
                Value* element = builder.CreateLoad(
                    i64_type, builder.CreateGEP(
                        i64_type, array,
                        builder.CreateAdd(adjusted, ConstantInt::get(i64_type, 2))));
                builder.CreateBr(done);
                builder.SetInsertPoint(outside);
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                PHINode* result = builder.CreatePHI(i64_type, 2, "index_result");
                result->addIncoming(element, inside);
                result->addIncoming(ConstantInt::get(i64_type, 0), outside);
                builder.CreateStore(result, temp(eval_depth));
                Meta result_meta;
                Kind container_kind = meta[static_cast<size_t>(eval_depth)].kind;
                if (container_kind == Kind::String || container_kind == Kind::StringArray) {
                    result_meta.kind = Kind::String;
                } else if (meta[static_cast<size_t>(eval_depth)].class_name == "<any>") {
                    // elements of an `any...` pack are boxes
                    result_meta.kind = Kind::Box;
                    result_meta.dynamic = true;
                } else {
                    result_meta = array_element_meta(
                        meta[static_cast<size_t>(eval_depth)].class_name);
                }
                meta[static_cast<size_t>(eval_depth)] = result_meta;
                eval_depth++;
                break;
            }
            case OpCode::SetIndex: {
                eval_depth -= 3;
                Meta stored_value_meta = meta[static_cast<size_t>(eval_depth + 2)];
                if (meta[static_cast<size_t>(eval_depth)].kind == Kind::String) {
                    // the VM ignores writes into strings (they are immutable)
                    builder.CreateStore(load(eval_depth + 2), temp(eval_depth));
                    meta[static_cast<size_t>(eval_depth)] = stored_value_meta;
                    eval_depth++;
                    break;
                }
                Value* array = builder.CreateIntToPtr(load(eval_depth), PointerType::get(context, 0));
                Value* index_value = load(eval_depth + 1);
                Value* new_value = load(eval_depth + 2);
                Value* count = builder.CreateLoad(
                    i64_type, builder.CreateGEP(i64_type, array, ConstantInt::get(i64_type, 0)));
                Value* adjusted = builder.CreateAdd(
                    index_value,
                    builder.CreateSelect(
                        builder.CreateICmpSLT(index_value, ConstantInt::get(i64_type, 0)),
                        count, ConstantInt::get(i64_type, 0)));
                Value* in_range = builder.CreateAnd(
                    builder.CreateICmpSGE(adjusted, ConstantInt::get(i64_type, 0)),
                    builder.CreateICmpSLT(adjusted, count));
                BasicBlock* inside = BasicBlock::Create(context, "set_inside", function);
                BasicBlock* done = BasicBlock::Create(context, "set_done", function);
                builder.CreateCondBr(in_range, inside, done);
                builder.SetInsertPoint(inside);
                builder.CreateStore(
                    new_value,
                    builder.CreateGEP(i64_type, array,
                                     builder.CreateAdd(adjusted, ConstantInt::get(i64_type, 2))));
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                builder.CreateStore(new_value, temp(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = stored_value_meta;
                eval_depth++;
                break;
            }
            case OpCode::SetField: {
                std::string name = constant_text(proto, inst.operand);
                Meta object = meta[static_cast<size_t>(eval_depth - 2)];
                if (object.kind != Kind::Object) {
                    return fail("SetField on a value that is not an object");
                }
                int index = field_index(object.class_name, name);
                if (index < 0) {
                    // the VM creates fields on demand; the native layout is fixed
                    return fail("class '" + object.class_name + "' has no field '" + name + "'");
                }
                Value* raw_pointer = load(eval_depth - 2);
                BasicBlock* inside = BasicBlock::Create(context, "set_inside", function);
                BasicBlock* done = BasicBlock::Create(context, "set_done", function);
                builder.CreateCondBr(
                    builder.CreateICmpNE(raw_pointer, ConstantInt::get(i64_type, 0)),
                    inside, done);
                builder.SetInsertPoint(inside);
                builder.CreateStore(
                    load(eval_depth - 1),
                    builder.CreateGEP(
                        i64_type, builder.CreateIntToPtr(raw_pointer, PointerType::get(context, 0)),
                        ConstantInt::get(i64_type, index)));
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                // SetField leaves the stored value on the stack
                builder.CreateStore(load(eval_depth - 1), temp(eval_depth - 2));
                meta[static_cast<size_t>(eval_depth - 2)] =
                    meta[static_cast<size_t>(eval_depth - 1)];
                eval_depth--;
                break;
            }
            case OpCode::NewInstance: {
                Meta source = meta[static_cast<size_t>(eval_depth - 1)];
                if (source.kind != Kind::Class) {
                    return fail("NewInstance needs a class value");
                }
                builder.CreateStore(allocate_instance(source.class_name), temp(eval_depth - 1));
                meta[static_cast<size_t>(eval_depth - 1)] = Meta{};
                meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Object;
                meta[static_cast<size_t>(eval_depth - 1)].class_name = source.class_name;
                break;
            }
            case OpCode::SuperGet: {
                std::string name = constant_text(proto, inst.operand);
                Meta receiver = meta[static_cast<size_t>(eval_depth - 1)];
                if (receiver.kind != Kind::Object) {
                    return fail("super on a value that is not an object");
                }
                const ClassInfo* klass = find_class(receiver.class_name);
                std::string parent = klass ? klass->parent : "";
                std::string owner = parent.empty() ? "" : find_method_owner(parent, name);
                if (owner.empty()) {
                    return fail("no super method '" + name + "' in class '" +
                                receiver.class_name + "'");
                }
                // the slot keeps the receiver; the parent's implementation is
                // called by name
                meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Method;
                meta[static_cast<size_t>(eval_depth - 1)].class_name = owner;
                meta[static_cast<size_t>(eval_depth - 1)].method_name = name;
                break;
            }
            case OpCode::GetField: {
                std::string name = constant_text(proto, inst.operand);
                Meta source = meta[static_cast<size_t>(eval_depth - 1)];
                if (source.kind == Kind::Object) {
                    if (name == "Class") {
                        // the VM's built-in .Class member
                        builder.CreateStore(
                            builder.CreatePtrToInt(
                                builder.CreateGlobalString(source.class_name), i64_type),
                            temp(eval_depth - 1));
                        meta[static_cast<size_t>(eval_depth - 1)] = Meta{};
                        meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::String;
                        break;
                    }
                    int index = field_index(source.class_name, name);
                    if (index < 0) {
                        std::string owner = find_method_owner(source.class_name, name);
                        if (owner.empty()) {
                            return fail("class '" + source.class_name +
                                        "' has no field or method '" + name + "'");
                        }
                        // a bound method: the slot keeps the receiver and the
                        // call below resolves the method statically
                        meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Method;
                        meta[static_cast<size_t>(eval_depth - 1)].class_name = owner;
                        meta[static_cast<size_t>(eval_depth - 1)].method_name = name;
                        break;
                    }
                    // a null object has no fields; the VM gives null
                    Value* raw_pointer = load(eval_depth - 1);
                    BasicBlock* inside = BasicBlock::Create(context, "field_inside", function);
                    BasicBlock* outside = BasicBlock::Create(context, "field_outside", function);
                    BasicBlock* done = BasicBlock::Create(context, "field_done", function);
                    builder.CreateCondBr(
                        builder.CreateICmpEQ(raw_pointer, ConstantInt::get(i64_type, 0)),
                        outside, inside);
                    builder.SetInsertPoint(inside);
                    Value* field_value = builder.CreateLoad(
                        i64_type,
                        builder.CreateGEP(
                            i64_type, builder.CreateIntToPtr(raw_pointer, PointerType::get(context, 0)),
                            ConstantInt::get(i64_type, index)));
                    builder.CreateBr(done);
                    builder.SetInsertPoint(outside);
                    builder.CreateBr(done);
                    builder.SetInsertPoint(done);
                    PHINode* result = builder.CreatePHI(i64_type, 2, "field_result");
                    result->addIncoming(field_value, inside);
                    result->addIncoming(ConstantInt::get(i64_type, 0), outside);
                    builder.CreateStore(result, temp(eval_depth - 1));
                    meta[static_cast<size_t>(eval_depth - 1)] =
                        meta_for_declared_type(field_declared_type(source.class_name, name));
                    break;
                }
                if (source.kind == Kind::Class) {
                    std::string owner = find_method_owner(source.class_name, name);
                    if (owner.empty()) {
                        return fail("class '" + source.class_name +
                                    "' has no static member '" + name + "'");
                    }
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Method;
                    meta[static_cast<size_t>(eval_depth - 1)].class_name = owner;
                    meta[static_cast<size_t>(eval_depth - 1)].method_name = name;
                    break;
                }
                if (source.kind == Kind::Box) {
                    // dynamic member: a method of the runtime class, else null
                    for (const std::string& class_name : class_names) {
                        if (field_index(class_name, name) >= 0) {
                            return fail("field access on a dynamically typed value is not "
                                        "supported ('" + name + "')");
                        }
                    }
                    if (name == "Class") {
                        return fail("'.Class' on a dynamically typed value is not supported");
                    }
                    Type* pointer_type = PointerType::get(context, 0);
                    Value* raw = load(eval_depth - 1);
                    BasicBlock* before = builder.GetInsertBlock();
                    BasicBlock* loaded = BasicBlock::Create(context, "member_load", function);
                    BasicBlock* done = BasicBlock::Create(context, "member_done", function);
                    builder.CreateCondBr(
                        builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0)), loaded, done);
                    builder.SetInsertPoint(loaded);
                    Value* pointer = builder.CreateIntToPtr(raw, pointer_type);
                    Value* tag = builder.CreateLoad(i64_type, pointer);
                    Value* payload = builder.CreateLoad(
                        i64_type,
                        builder.CreateGEP(i64_type, pointer, ConstantInt::get(i64_type, 1)));
                    Value* bound = ConstantInt::get(i64_type, 0);
                    for (size_t id = 0; id < class_names.size(); id++) {
                        std::string owner = find_method_owner(class_names[id], name);
                        if (owner.empty()) {
                            continue;
                        }
                        auto found_proto = method_protos.find(owner + "::" + name);
                        if (found_proto == method_protos.end()) {
                            continue;
                        }
                        bound = builder.CreateSelect(
                            builder.CreateICmpEQ(
                                tag, ConstantInt::get(i64_type, 100 + static_cast<long long>(id))),
                            make_box(ConstantInt::get(i64_type, 10000 + found_proto->second),
                                     payload),
                            bound);
                    }
                    BasicBlock* loaded_end = builder.GetInsertBlock();
                    builder.CreateBr(done);
                    builder.SetInsertPoint(done);
                    PHINode* result_phi = builder.CreatePHI(i64_type, 2);
                    result_phi->addIncoming(ConstantInt::get(i64_type, 0), before);
                    result_phi->addIncoming(bound, loaded_end);
                    builder.CreateStore(result_phi, temp(eval_depth - 1));
                    meta[static_cast<size_t>(eval_depth - 1)] = Meta{};
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Box;
                    meta[static_cast<size_t>(eval_depth - 1)].method_name = name;
                    meta[static_cast<size_t>(eval_depth - 1)].dynamic = true;
                    break;
                }
                if (source.kind == Kind::Null) {
                    // null has no members; the VM returns null
                    builder.CreateStore(ConstantInt::get(i64_type, 0), temp(eval_depth - 1));
                    meta[static_cast<size_t>(eval_depth - 1)] = Meta{};
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Null;
                    break;
                }
                // .Length is the only field the native subset can reach
                if (source.kind == Kind::String) {
                    Value* pointer = builder.CreateIntToPtr(
                        load(eval_depth - 1), PointerType::get(context, 0));
                    builder.CreateStore(builder.CreateCall(strlen_function, {pointer}),
                                        temp(eval_depth - 1));
                } else {
                    Value* array = builder.CreateIntToPtr(load(eval_depth - 1),
                                                         PointerType::get(context, 0));
                    Value* count = builder.CreateLoad(
                        i64_type, builder.CreateGEP(i64_type, array, ConstantInt::get(i64_type, 0)));
                    builder.CreateStore(count, temp(eval_depth - 1));
                }
                meta[static_cast<size_t>(eval_depth - 1)] = Meta{};
                break;
            }
            case OpCode::Length: {
                // foreach uses this opcode; the value shapes match GetField's
                // .Length (a string, or an array's [count][capacity][...] block)
                if (meta[static_cast<size_t>(eval_depth - 1)].kind == Kind::String) {
                    Value* pointer = builder.CreateIntToPtr(
                        load(eval_depth - 1), PointerType::get(context, 0));
                    builder.CreateStore(builder.CreateCall(strlen_function, {pointer}),
                                        temp(eval_depth - 1));
                } else {
                    Value* array = builder.CreateIntToPtr(load(eval_depth - 1),
                                                         PointerType::get(context, 0));
                    Value* count = builder.CreateLoad(
                        i64_type, builder.CreateGEP(i64_type, array, ConstantInt::get(i64_type, 0)));
                    builder.CreateStore(count, temp(eval_depth - 1));
                }
                meta[static_cast<size_t>(eval_depth - 1)] = Meta{};
                break;
            }
            case OpCode::Cast: {
                std::string type = proto.constants[static_cast<size_t>(inst.operand)].string_value;
                std::string base = type.substr(0, type.find_first_of("<*["));
                if (base == "i128" || base == "u128") {
                    return fail("128-bit integers are not supported");
                }
                Value* raw = load(eval_depth - 1);
                Kind operand = meta[static_cast<size_t>(eval_depth - 1)].kind;
                if (inst.operand2 == 1 && operand == Kind::Object) {
                    // dynamic_cast: the class or one of its ancestors, else null
                    if (!class_matches(meta[static_cast<size_t>(eval_depth - 1)].class_name, base)) {
                        builder.CreateStore(ConstantInt::get(i64_type, 0), temp(eval_depth - 1));
                        meta[static_cast<size_t>(eval_depth - 1)] = Meta{};
                        meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Null;
                    }
                    break;
                }
                if (inst.operand2 == 2) {
                    // bit_cast reinterprets the 64-bit register pattern; the
                    // VM keeps only the low 64 bits of the source
                    if (base == "f32" || base == "f64" || base == "f16") {
                        Value* as_double = builder.CreateBitCast(raw, double_type);
                        if (base == "f32" || base == "f16") {
                            as_double = builder.CreateFPExt(
                                builder.CreateFPTrunc(as_double, Type::getFloatTy(context)),
                                double_type);
                        }
                        builder.CreateStore(builder.CreateBitCast(as_double, i64_type),
                                            temp(eval_depth - 1));
                        meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Float;
                        break;
                    }
                    int bits = 64;
                    bool signed_value = true;
                    if (base.size() > 1 && (base[0] == 'i' || base[0] == 'u') &&
                        std::isdigit(static_cast<unsigned char>(base[1]))) {
                        try {
                            bits = std::stoi(base.substr(1));
                        } catch (...) {
                            bits = 64;
                        }
                        signed_value = base[0] == 'i';
                    }
                    if (bits < 64) {
                        Type* narrow = Type::getIntNTy(context, static_cast<unsigned>(bits));
                        Value* truncated = builder.CreateTrunc(raw, narrow);
                        raw = signed_value ? builder.CreateSExt(truncated, i64_type)
                                           : builder.CreateZExt(truncated, i64_type);
                    }
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Int;
                    meta[static_cast<size_t>(eval_depth - 1)].unsigned_value = !signed_value;
                    builder.CreateStore(raw, temp(eval_depth - 1));
                    break;
                }
                if (base == "f32" || base == "f64" || base == "f16") {
                    Value* as_double = to_double_value(raw, operand);
                    if (base == "f32" || base == "f16") {
                        as_double = builder.CreateFPExt(
                            builder.CreateFPTrunc(as_double, Type::getFloatTy(context)),
                            double_type);
                    }
                    builder.CreateStore(builder.CreateBitCast(as_double, i64_type),
                                        temp(eval_depth - 1));
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Float;
                    break;
                }
                if (base == "string" && operand != Kind::String && operand != Kind::Box) {
                    // the VM's cast is to_string; it must run before the
                    // numeric conversions below (a float would become an int)
                    Meta operand_meta = meta[static_cast<size_t>(eval_depth - 1)];
                    raw = to_text(raw, operand, operand_meta.class_name,
                                  operand_meta.unsigned_value);
                    builder.CreateStore(raw, temp(eval_depth - 1));
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::String;
                    break;
                }
                if (operand == Kind::Float) {
                    Value* as_double = builder.CreateBitCast(raw, double_type);
                    raw = builder.CreateFPToSI(as_double, i64_type);
                }
                if (operand == Kind::Box && base != "string") {
                    raw = dynamic_int(raw);
                }
                if (base == "bool") {
                    Value* nonzero = builder.CreateICmpNE(raw, ConstantInt::get(i64_type, 0));
                    raw = builder.CreateZExt(nonzero, i64_type);
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Bool;
                } else if (base == "i1") {
                    Value* bit = builder.CreateAnd(raw, ConstantInt::get(i64_type, 1));
                    raw = builder.CreateNeg(bit);
                } else if (base == "u1") {
                    raw = builder.CreateAnd(raw, ConstantInt::get(i64_type, 1));
                    meta[static_cast<size_t>(eval_depth - 1)].unsigned_value = true;
                } else if (base.size() > 1 && (base[0] == 'i' || base[0] == 'u') &&
                           std::isdigit(static_cast<unsigned char>(base[1]))) {
                    int bits = 64;
                    try {
                        bits = std::stoi(base.substr(1));
                    } catch (...) {
                        bits = 64;
                    }
                    bool signed_value = base[0] == 'i';
                    if (bits < 64) {
                        Type* narrow = Type::getIntNTy(context, static_cast<unsigned>(bits));
                        Value* truncated = builder.CreateTrunc(raw, narrow);
                        raw = signed_value ? builder.CreateSExt(truncated, i64_type)
                                           : builder.CreateZExt(truncated, i64_type);
                    }
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::Int;
                    meta[static_cast<size_t>(eval_depth - 1)].unsigned_value = !signed_value;
                } else if (base == "char") {
                    // the VM's char cast is a one-character string
                    Type* i8_type = Type::getInt8Ty(context);
                    Value* memory = builder.CreateCall(
                        malloc_function, {ConstantInt::get(i64_type, 2)});
                    builder.CreateStore(builder.CreateTrunc(raw, i8_type), memory);
                    builder.CreateStore(ConstantInt::get(i8_type, 0),
                                        builder.CreateGEP(i8_type, memory,
                                                          ConstantInt::get(i64_type, 1)));
                    raw = builder.CreatePtrToInt(memory, i64_type);
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::String;
                }
                if (base == "string" && operand == Kind::Box) {
                    builder.CreateStore(
                        builder.CreatePtrToInt(dynamic_text(raw), i64_type),
                        temp(eval_depth - 1));
                    meta[static_cast<size_t>(eval_depth - 1)].kind = Kind::String;
                    break;
                }
                if (base == "string" && operand != Kind::String && operand != Kind::Box) {
                    // handled above
                    break;
                }
                builder.CreateStore(raw, temp(eval_depth - 1));
                break;
            }
            case OpCode::Return: {
                Value* result = eval_depth > 0
                    ? static_cast<Value*>(load(eval_depth - 1))
                    : static_cast<Value*>(ConstantInt::get(i64_type, 0));
                // an `any` return is always a tagged box, so callers can rely
                // on the declared type
                if (eval_depth > 0 &&
                    base_type_name(proto.return_type) == "any" &&
                    !is_aggregate_type(proto.return_type) &&
                    meta[static_cast<size_t>(eval_depth - 1)].kind != Kind::Box) {
                    Value* boxed = box_value(result, meta[static_cast<size_t>(eval_depth - 1)]);
                    if (!boxed) {
                        return fail("cannot return this value as 'any'");
                    }
                    result = boxed;
                }
                builder.CreateRet(result);
                eval_depth = 0;
                reachable = false;
                break;
            }
            case OpCode::Argc:
                push(builder.CreateLoad(i64_type, argc_slot), Kind::Int);
                break;
            default:
                return fail("unsupported opcode " + op_code_name(inst.op));
        }
        if (!builder.GetInsertBlock()->hasTerminator() && pc + 1 < proto.code.size()) {
            builder.CreateBr(blocks[pc + 1]);
        }
    }

    if (!blocks.back()->hasTerminator()) {
        builder.SetInsertPoint(blocks.back());
        builder.CreateRet(ConstantInt::get(i64_type, 0));
    }
    // captured reads in nested functions use these shapes
    proto_slot_meta[proto_index] = slot_meta;
    return true;
}

}  // namespace

bool emit_llvm_object(const Chunk& program, const std::string& path, std::string& error,
                      NativeLinkInfo* link_info, const NativeOptions& options) {
    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
    InitializeNativeTargetAsmParser();
    Emitter emitter;
    return emitter.emit(program, path, error, link_info, options);
}

}  // namespace Jaco

#else

namespace Jaco {

bool emit_llvm_object(const Chunk& program, const std::string& path, std::string& error,
                      NativeLinkInfo* link_info, const NativeOptions& options) {
    (void)program;
    (void)path;
    (void)link_info;
    (void)options;
    error = "LLVM support was not compiled in (enable the llvm feature and provide LLVM)";
    return false;
}

}

#endif


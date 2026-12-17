#include "jaco/Lsp.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "jaco/Common.hpp"
#include "jaco/Compiler.hpp"
#include "jaco/Diagnostics.hpp"
#include "jaco/Formatter.hpp"
#include "jaco/Json.hpp"
#include "jaco/Parser.hpp"
#include "jaco/Project.hpp"

namespace Jaco {

namespace {

std::string trim_text(const std::string& text) {
    size_t start = 0;
    size_t end = text.size();
    while (start < end && std::isspace(static_cast<unsigned char>(text[start]))) start++;
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) end--;
    return text.substr(start, end - start);
}

std::string uri_to_path(const std::string& uri) {
    if (uri.rfind("file://", 0) != 0) {
        return "";
    }
    std::string path = uri.substr(7);
    std::string decoded;
    for (size_t index = 0; index < path.size(); index++) {
        if (path[index] == '%' && index + 2 < path.size()) {
            decoded += static_cast<char>(std::strtol(path.substr(index + 1, 2).c_str(), nullptr, 16));
            index += 2;
        } else {
            decoded += path[index];
        }
    }
#ifdef _WIN32
    if (decoded.size() >= 3 && decoded[0] == '/' && decoded[2] == ':') {
        decoded = decoded.substr(1);
    }
#endif
    return decoded;
}

bool read_message(JsonValue& message) {
    std::string header;
    size_t length = 0;
    bool any = false;
    while (std::getline(std::cin, header)) {
        any = true;
        if (!header.empty() && header.back() == '\r') {
            header.pop_back();
        }
        if (header.empty()) {
            break;
        }
        size_t colon = header.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        std::string key = header.substr(0, colon);
        std::string value = trim_text(header.substr(colon + 1));
        if (key == "Content-Length") {
            length = static_cast<size_t>(std::strtoul(value.c_str(), nullptr, 10));
        }
    }
    if (!any || length == 0) {
        return false;
    }
    std::string body(length, '\0');
    std::cin.read(&body[0], static_cast<std::streamsize>(length));
    if (!std::cin) {
        return false;
    }
    try {
        message = JsonValue::parse(body);
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

void send_message(const JsonValue& message) {
    std::string body = message.dump();
    std::cout << "Content-Length: " << body.size() << "\r\n\r\n" << body;
    std::cout.flush();
}

void send_response(const JsonValue& id, JsonValue result) {
    JsonValue response = JsonValue::object();
    response.set("jsonrpc", JsonValue::string("2.0"));
    response.set("id", id);
    response.set("result", std::move(result));
    send_message(response);
}

void send_error(const JsonValue& id, int code, const std::string& message) {
    JsonValue error = JsonValue::object();
    error.set("code", JsonValue::integer(code));
    error.set("message", JsonValue::string(message));
    JsonValue response = JsonValue::object();
    response.set("jsonrpc", JsonValue::string("2.0"));
    response.set("id", id);
    response.set("error", error);
    send_message(response);
}

void notify(const std::string& method, JsonValue params) {
    JsonValue message = JsonValue::object();
    message.set("jsonrpc", JsonValue::string("2.0"));
    message.set("method", JsonValue::string(method));
    message.set("params", std::move(params));
    send_message(message);
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    return lines;
}

bool is_word_char(char character) {
    return std::isalnum(static_cast<unsigned char>(character)) || character == '_';
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.rfind(prefix, 0) == 0;
}

// A light index of one document used for completions and definitions.
struct MemberInfo {
    std::string name;
    TypeRef type;
    std::vector<std::string> params;
    int line = 1;
};

struct ClassInfo {
    std::string name;
    std::string parent;
    int line = 1;
    std::vector<MemberInfo> fields;
    std::vector<MemberInfo> methods;
};

struct LocalInfo {
    std::string name;
    TypeRef type;
    int line = 1;
};

struct DocumentIndex {
    int cursor_line = 0;
    std::set<std::string> globals;
    std::map<std::string, int> global_lines;
    std::map<std::string, std::vector<std::string>> functions;
    std::map<std::string, ClassInfo> classes;
    std::vector<LocalInfo> locals;
    std::vector<std::string> using_namespaces;
    std::string current_class;
};

int subtree_max_line(const NodePtr& node) {
    if (!node) {
        return 0;
    }
    int result = node->line;
    for (const NodePtr& child : node->children) {
        result = std::max(result, subtree_max_line(child));
    }
    for (const NodePtr& child : node->body) {
        result = std::max(result, subtree_max_line(child));
    }
    return result;
}

void index_node(const NodePtr& node, const std::string& prefix,
                const std::string& class_context, DocumentIndex& index) {
    if (!node) {
        return;
    }
    switch (node->kind) {
        case NodeKind::Namespace:
            for (const NodePtr& inner : node->body) {
                index_node(inner, prefix + node->name + ".", class_context, index);
            }
            return;
        case NodeKind::FnDecl:
        case NodeKind::Constructor: {
            index.globals.insert(prefix + node->name);
            index.global_lines[prefix + node->name] = node->line;
            std::vector<std::string> parameter_names;
            for (const Param& param : node->params) {
                if (!param.name.empty()) {
                    parameter_names.push_back(param.name);
                }
            }
            index.functions[prefix + node->name] = parameter_names;
            if (node->line <= index.cursor_line) {
                for (const Param& param : node->params) {
                    if (param.name.empty()) {
                        continue;
                    }
                    index.locals.push_back({param.name, param.type, node->line});
                }
            }
            for (const NodePtr& child : node->children) {
                index_node(child, prefix, class_context, index);
            }
            return;
        }
        case NodeKind::UsingDirective:
            if (node->line <= index.cursor_line) {
                index.using_namespaces.push_back(node->name);
            }
            return;
        case NodeKind::StructDecl:
        case NodeKind::ClassDecl: {
            ClassInfo info;
            info.name = prefix + node->name;
            info.parent = node->text;
            info.line = node->line;
            std::string context = class_context;
            if (index.cursor_line >= node->line && index.cursor_line <= subtree_max_line(node)) {
                context = prefix + node->name;
            }
            for (const NodePtr& member : node->children) {
                if (member->kind == NodeKind::Field && member->text != "static") {
                    MemberInfo field;
                    field.name = member->name;
                    field.type = member->type;
                    field.line = member->line;
                    info.fields.push_back(field);
                } else if (member->kind == NodeKind::FnDecl) {
                    MemberInfo method;
                    method.name = member->name;
                    method.line = member->line;
                    for (const Param& param : member->params) {
                        if (!param.name.empty()) {
                            method.params.push_back(param.name);
                        }
                    }
                    info.methods.push_back(method);
                }
            }
            index.classes[prefix + node->name] = info;
            index.classes[node->name] = info;
            for (const NodePtr& member : node->children) {
                if (member->kind == NodeKind::FnDecl || member->kind == NodeKind::Constructor) {
                    index_node(member, prefix, context, index);
                }
            }
            return;
        }
        case NodeKind::EnumDecl:
            for (const NodePtr& member : node->children) {
                index.globals.insert(prefix + node->name + "." + member->name);
                index.global_lines[prefix + node->name + "." + member->name] = member->line;
            }
            return;
        case NodeKind::GlobalVar:
            index.globals.insert(prefix + node->name);
            index.global_lines[prefix + node->name] = node->line;
            return;
        case NodeKind::TypedefDecl:
            return;
        case NodeKind::LetStmt:
            if (node->line <= index.cursor_line) {
                index.locals.push_back({node->name, node->type, node->line});
            }
            break;
        case NodeKind::ForeachStmt:
            if (node->line <= index.cursor_line) {
                for (const std::string& name : node->names) {
                    index.locals.push_back({name, TypeRef(), node->line});
                }
            }
            break;
        default:
            break;
    }
    for (const NodePtr& child : node->children) {
        index_node(child, prefix, class_context, index);
    }
    for (const NodePtr& child : node->body) {
        index_node(child, prefix, class_context, index);
    }
}

JsonValue completion_item(const std::string& label, int kind) {
    JsonValue item = JsonValue::object();
    item.set("label", JsonValue::string(label));
    item.set("kind", JsonValue::integer(kind));
    return item;
}

struct CompletionContext {
    int line = 0;
    int word_start = 0;
    std::string word;
    JsonValue items = JsonValue::array();
    std::set<std::string> seen;

    void add_text(const std::string& name, int kind) {
        if (name.empty() || !starts_with(name, word) || !seen.insert(name).second) {
            return;
        }
        items.push(completion_item(name, kind));
    }

    void add_snippet(const std::string& label, int kind, const std::string& snippet) {
        if (label.empty() || !starts_with(label, word) || !seen.insert(label).second) {
            return;
        }
        JsonValue item = completion_item(label, kind);
        item.set("insertTextFormat", JsonValue::integer(2));
        JsonValue start = JsonValue::object();
        start.set("line", JsonValue::integer(line));
        start.set("character", JsonValue::integer(word_start));
        JsonValue end = JsonValue::object();
        end.set("line", JsonValue::integer(line));
        end.set("character", JsonValue::integer(word_start + static_cast<int>(word.size())));
        JsonValue range = JsonValue::object();
        range.set("start", start);
        range.set("end", end);
        JsonValue edit = JsonValue::object();
        edit.set("range", range);
        edit.set("newText", JsonValue::string(snippet));
        item.set("textEdit", edit);
        items.push(item);
    }

    void add_function(const std::string& name, const std::vector<std::string>& params, int kind) {
        std::string snippet = name + "(";
        for (size_t index = 0; index < params.size(); index++) {
            if (index > 0) {
                snippet += ", ";
            }
            snippet += "${" + std::to_string(index + 1) + ":" + params[index] + "}";
        }
        if (params.empty()) {
            snippet += "$0";
        }
        snippet += ")";
        add_snippet(name, kind, snippet);
    }
};

std::string resolve_receiver(const DocumentIndex& index, const std::string& receiver) {
    if (receiver == "this") {
        return index.current_class;
    }
    for (auto entry = index.locals.rbegin(); entry != index.locals.rend(); ++entry) {
        if (entry->name == receiver && !entry->type.name.empty()) {
            return entry->type.name;
        }
    }
    if (index.classes.count(receiver)) {
        return receiver;
    }
    return "";
}

bool has_global_prefix(const DocumentIndex& index, const std::string& path) {
    std::string prefix = path + ".";
    for (const std::string& name : index.globals) {
        if (name == path || starts_with(name, prefix)) {
            return true;
        }
    }
    return false;
}

// Resolves a dotted path through the document's using namespace directives.
std::string resolve_prefix(const DocumentIndex& index, const std::string& path) {
    if (index.classes.count(path) || has_global_prefix(index, path)) {
        return path;
    }
    for (auto entry = index.using_namespaces.rbegin(); entry != index.using_namespaces.rend(); ++entry) {
        std::string candidate = *entry + "." + path;
        if (index.classes.count(candidate) || has_global_prefix(index, candidate)) {
            return candidate;
        }
    }
    return "";
}

void add_members(const DocumentIndex& index, const std::string& class_name, CompletionContext& context) {
    std::string current = class_name;
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        auto found = index.classes.find(current);
        if (found == index.classes.end()) {
            break;
        }
        for (const MemberInfo& field : found->second.fields) {
            context.add_text(field.name, 5);
        }
        for (const MemberInfo& method : found->second.methods) {
            context.add_function(method.name, method.params, 2);
        }
        current = found->second.parent;
    }
}

void add_segments(const DocumentIndex& index, const std::string& path, CompletionContext& context) {
    std::string prefix = path.empty() ? "" : path + ".";
    for (const std::string& name : index.globals) {
        if (!starts_with(name, prefix)) {
            continue;
        }
        std::string rest = name.substr(prefix.size());
        size_t dot = rest.find('.');
        if (dot != std::string::npos) {
            context.add_text(rest.substr(0, dot), 9);
            continue;
        }
        auto function = index.functions.find(name);
        if (function != index.functions.end()) {
            context.add_function(rest, function->second, 3);
        } else {
            context.add_text(rest, 5);
        }
    }
}

JsonValue completions(const DocumentIndex& index, const std::string& line_prefix, int line) {
    CompletionContext context;
    context.line = line;
    size_t start = line_prefix.size();
    while (start > 0 && is_word_char(line_prefix[start - 1])) {
        start--;
    }
    context.word_start = static_cast<int>(start);
    context.word = line_prefix.substr(start);
    std::string before = line_prefix.substr(0, start);
    while (!before.empty() && before.back() == ' ') {
        before.pop_back();
    }

    if (!before.empty() && before.back() == '.') {
        size_t receiver_end = before.size() - 1;
        size_t receiver_start = receiver_end;
        while (receiver_start > 0 && is_word_char(before[receiver_start - 1])) {
            receiver_start--;
        }
        std::string receiver = before.substr(receiver_start, receiver_end - receiver_start);
        std::string class_name = resolve_receiver(index, receiver);
        if (!class_name.empty()) {
            add_members(index, class_name, context);
        } else {
            std::string resolved = resolve_prefix(index, receiver);
            if (!resolved.empty()) {
                add_segments(index, resolved, context);
            }
        }
        return context.items;
    }

    if (before.size() >= 2 && before.substr(before.size() - 2) == "::") {
        std::string path = before.substr(0, before.size() - 2);
        size_t path_start = path.size();
        while (path_start > 0 && (is_word_char(path[path_start - 1]) || path[path_start - 1] == '.')) {
            path_start--;
        }
        path = path.substr(path_start);
        std::string normalized;
        for (size_t index_char = 0; index_char < path.size(); index_char++) {
            if (path[index_char] == ':' && index_char + 1 < path.size() && path[index_char + 1] == ':') {
                normalized += '.';
                index_char++;
            } else {
                normalized += path[index_char];
            }
        }
        std::string resolved = resolve_prefix(index, normalized);
        if (!resolved.empty()) {
            if (index.classes.count(resolved)) {
                add_members(index, resolved, context);
            } else {
                add_segments(index, resolved, context);
            }
        }
        return context.items;
    }

    for (auto entry = index.locals.rbegin(); entry != index.locals.rend(); ++entry) {
        context.add_text(entry->name, 6);
    }
    add_segments(index, "", context);
    for (auto entry = index.using_namespaces.rbegin(); entry != index.using_namespaces.rend(); ++entry) {
        add_segments(index, *entry, context);
    }
    for (const auto& pair : index.classes) {
        if (pair.first.find('.') == std::string::npos) {
            context.add_text(pair.first, 22);
        }
    }
    static const struct { const char* word; const char* snippet; } keyword_snippets[] = {
        {"fn", "fn ${1:name}(${2}) -> ${3:void} {\n\t$0\n}"},
        {"if", "if (${1:condition}) {\n\t$0\n}"},
        {"while", "while (${1:condition}) {\n\t$0\n}"},
        {"for", "for (${1:i64 i = 0}; ${2:i < count}; ${3:i++}) {\n\t$0\n}"},
        {"foreach", "foreach (${1:item} in ${2:items}) {\n\t$0\n}"},
        {"switch", "switch (${1:value}) {\n\tcase ${2:1}:\n\t\t$0\n\t\tbreak\n}"},
        {"match", "match (${1:value}) {\n\t${2:_} => $0\n}"},
        {"struct", "struct ${1:Name} {\n\t$0\n}"},
        {"class", "class ${1:Name} {\n\t$0\n}"},
        {"enum", "enum ${1:Name} {\n\t$0\n}"},
        {"namespace", "namespace ${1:Name} {\n\t$0\n}"},
        {nullptr, nullptr},
    };
    for (int index_keyword = 0; keyword_snippets[index_keyword].word; index_keyword++) {
        context.add_snippet(keyword_snippets[index_keyword].word, 14,
                            keyword_snippets[index_keyword].snippet);
    }
    static const char* plain_keywords[] = {
        "import", "from", "using", "extern", "typedef", "return", "break",
        "continue", "else", "do", "in", "case", "default", "constructor",
        "public", "private", "static", "mutable", "const", "constexpr", "as",
        "lambda", "true", "false", "null", "this", "super"
    };
    for (const char* keyword : plain_keywords) {
        context.add_text(keyword, 14);
    }
    return context.items;
}

// The word under the cursor resolved through locals, globals, class members
// and the using namespaces; `line` stays 0 when nothing is known.
struct WordTarget {
    std::string word;
    int line = 0;
    size_t start = 0;
    size_t end = 0;
};

WordTarget resolve_word(const DocumentIndex& index, const std::vector<std::string>& lines,
                        int line, int character) {
    WordTarget target;
    if (line < 0 || line >= static_cast<int>(lines.size())) {
        return target;
    }
    const std::string& text = lines[static_cast<size_t>(line)];
    size_t position = static_cast<size_t>(std::max(character, 0));
    if (position > text.size()) {
        position = text.size();
    }
    size_t start = position;
    size_t end = position;
    while (start > 0 && is_word_char(text[start - 1])) start--;
    while (end < text.size() && is_word_char(text[end])) end++;
    const std::string word = text.substr(start, end - start);
    target.word = word;
    target.start = start;
    target.end = end;
    if (word.empty()) {
        return target;
    }

    // the dotted path before the word: a.b. or Ns::Sub::
    std::vector<std::string> segments;
    size_t cursor = start;
    while (cursor > 0) {
        size_t separator = cursor;
        if (cursor >= 2 && text[cursor - 1] == ':' && text[cursor - 2] == ':') {
            separator = cursor - 2;
        } else if (text[cursor - 1] == '.') {
            separator = cursor - 1;
        } else {
            break;
        }
        size_t begin = separator;
        while (begin > 0 && is_word_char(text[begin - 1])) begin--;
        if (begin == separator) {
            break;
        }
        segments.insert(segments.begin(), text.substr(begin, separator - begin));
        cursor = begin;
    }
    std::string receiver;
    for (const std::string& segment : segments) {
        receiver += (receiver.empty() ? "" : ".") + segment;
    }

    if (receiver.empty()) {
        for (auto entry = index.locals.rbegin(); entry != index.locals.rend(); ++entry) {
            if (entry->name == word && entry->line <= index.cursor_line) {
                target.line = entry->line;
                break;
            }
        }
        if (target.line == 0) {
            std::string path = resolve_prefix(index, word);
            if (path.empty()) {
                path = word;
            }
            auto found = index.global_lines.find(path);
            if (found != index.global_lines.end()) {
                target.line = found->second;
            }
        }
    } else {
        std::string path = resolve_prefix(index, receiver);
        if (!path.empty()) {
            auto found = index.global_lines.find(path + "." + word);
            if (found != index.global_lines.end()) {
                target.line = found->second;
            }
        }
        std::string current = resolve_receiver(index, receiver);
        for (int depth = 0; depth < 32 && !current.empty() && target.line == 0; depth++) {
            auto found = index.classes.find(current);
            if (found == index.classes.end()) {
                break;
            }
            for (const MemberInfo& field : found->second.fields) {
                if (field.name == word) {
                    target.line = field.line;
                    break;
                }
            }
            for (const MemberInfo& method : found->second.methods) {
                if (method.name == word) {
                    target.line = method.line;
                    break;
                }
            }
            current = found->second.parent;
        }
    }
    return target;
}

// Go to definition: the declaration of the word under the cursor.
JsonValue definition(const DocumentIndex& index, const std::string& uri,
                     const std::vector<std::string>& lines, int line, int character) {
    WordTarget target = resolve_word(index, lines, line, character);
    if (target.line == 0) {
        return JsonValue();
    }
    int target_index = target.line - 1;
    std::string target_text = target_index >= 0 && target_index < static_cast<int>(lines.size())
        ? lines[static_cast<size_t>(target_index)] : "";
    size_t column = target_text.find(target.word);
    if (column == std::string::npos) {
        column = 0;
    }
    JsonValue start_position = JsonValue::object();
    start_position.set("line", JsonValue::integer(target_index));
    start_position.set("character", JsonValue::integer(static_cast<long long>(column)));
    JsonValue end_position = JsonValue::object();
    end_position.set("line", JsonValue::integer(target_index));
    end_position.set("character", JsonValue::integer(static_cast<long long>(column + target.word.size())));
    JsonValue range = JsonValue::object();
    range.set("start", start_position);
    range.set("end", end_position);
    JsonValue location = JsonValue::object();
    location.set("uri", JsonValue::string(uri));
    location.set("range", range);
    return location;
}

// One whole-word occurrence of a name in the document.
struct Occurrence {
    int line = 0;
    size_t start = 0;
    size_t end = 0;
};

std::vector<Occurrence> find_word_occurrences(const std::vector<std::string>& lines,
                                              const std::string& word) {
    std::vector<Occurrence> occurrences;
    if (word.empty()) {
        return occurrences;
    }
    for (int line = 0; line < static_cast<int>(lines.size()); line++) {
        const std::string& text = lines[static_cast<size_t>(line)];
        size_t position = 0;
        while ((position = text.find(word, position)) != std::string::npos) {
            size_t after = position + word.size();
            bool starts_word = position == 0 || !is_word_char(text[position - 1]);
            bool ends_word = after >= text.size() || !is_word_char(text[after]);
            if (starts_word && ends_word) {
                occurrences.push_back({line, position, after});
            }
            position = after;
        }
    }
    return occurrences;
}

// Every occurrence of the word under the cursor that resolves to the same
// declaration (the declaration itself included). The light index is
// per-document, so this is a same-file answer; a dynamically typed receiver
// can make it miss uses.
std::vector<Occurrence> matching_occurrences(const DocumentIndex& index,
                                             const std::vector<std::string>& lines,
                                             int line, int character) {
    std::vector<Occurrence> matches;
    WordTarget target = resolve_word(index, lines, line, character);
    if (target.line == 0 || target.word.empty()) {
        return matches;
    }
    for (const Occurrence& occurrence : find_word_occurrences(lines, target.word)) {
        DocumentIndex probe = index;
        probe.cursor_line = occurrence.line + 1;
        WordTarget other = resolve_word(probe, lines, occurrence.line,
                                        static_cast<int>(occurrence.start));
        if (other.line == target.line && other.word == target.word) {
            matches.push_back(occurrence);
        }
    }
    return matches;
}

JsonValue occurrence_range(const Occurrence& occurrence) {
    JsonValue start = JsonValue::object();
    start.set("line", JsonValue::integer(occurrence.line));
    start.set("character", JsonValue::integer(static_cast<long long>(occurrence.start)));
    JsonValue end = JsonValue::object();
    end.set("line", JsonValue::integer(occurrence.line));
    end.set("character", JsonValue::integer(static_cast<long long>(occurrence.end)));
    JsonValue range = JsonValue::object();
    range.set("start", start);
    range.set("end", end);
    return range;
}

// Find references: every resolved occurrence of the word under the cursor.
JsonValue references(const DocumentIndex& index, const std::string& uri,
                     const std::vector<std::string>& lines, int line, int character) {
    JsonValue result = JsonValue::array();
    for (const Occurrence& occurrence : matching_occurrences(index, lines, line, character)) {
        JsonValue location = JsonValue::object();
        location.set("uri", JsonValue::string(uri));
        location.set("range", occurrence_range(occurrence));
        result.push(location);
    }
    return result;
}

// Rename: a workspace edit replacing every resolved occurrence.
JsonValue rename(const DocumentIndex& index, const std::string& uri,
                 const std::vector<std::string>& lines, int line, int character,
                 const std::string& new_name) {
    JsonValue edits = JsonValue::array();
    for (const Occurrence& occurrence : matching_occurrences(index, lines, line, character)) {
        JsonValue edit = JsonValue::object();
        edit.set("range", occurrence_range(occurrence));
        edit.set("newText", JsonValue::string(new_name));
        edits.push(edit);
    }
    JsonValue changes = JsonValue::object();
    changes.set(uri, edits);
    JsonValue result = JsonValue::object();
    result.set("changes", changes);
    return result;
}

// Hover: the declaration of the word under the cursor as a code block.
JsonValue hover(const DocumentIndex& index, const std::vector<std::string>& lines,
                int line, int character) {
    WordTarget target = resolve_word(index, lines, line, character);
    int target_index = target.line - 1;
    if (target.line == 0 || target_index < 0 || target_index >= static_cast<int>(lines.size())) {
        return JsonValue();
    }
    std::string declaration = lines[static_cast<size_t>(target_index)];
    size_t first = declaration.find_first_not_of(" \t");
    size_t last = declaration.find_last_not_of(" \t\r");
    if (first != std::string::npos && last != std::string::npos) {
        declaration = declaration.substr(first, last - first + 1);
    }
    JsonValue contents = JsonValue::object();
    contents.set("kind", JsonValue::string("markdown"));
    contents.set("value", JsonValue::string("```jaco\n" + declaration + "\n```"));
    JsonValue start_position = JsonValue::object();
    start_position.set("line", JsonValue::integer(line));
    start_position.set("character", JsonValue::integer(static_cast<long long>(target.start)));
    JsonValue end_position = JsonValue::object();
    end_position.set("line", JsonValue::integer(line));
    end_position.set("character", JsonValue::integer(static_cast<long long>(target.end)));
    JsonValue range = JsonValue::object();
    range.set("start", start_position);
    range.set("end", end_position);
    JsonValue result = JsonValue::object();
    result.set("contents", contents);
    result.set("range", range);
    return result;
}

std::string balance_source(const std::string& text) {
    std::string result = text;
    int braces = 0;
    int parens = 0;
    int brackets = 0;
    bool in_string = false;
    bool in_comment = false;
    for (size_t index = 0; index < text.size(); index++) {
        char character = text[index];
        if (in_comment) {
            if (character == '\n') in_comment = false;
            continue;
        }
        if (in_string) {
            if (character == '\\') index++;
            else if (character == '"') in_string = false;
            continue;
        }
        if (character == '/' && index + 1 < text.size() && text[index + 1] == '/') {
            in_comment = true;
            index++;
            continue;
        }
        if (character == '"') in_string = true;
        else if (character == '{') braces++;
        else if (character == '}') braces--;
        else if (character == '(') parens++;
        else if (character == ')') parens--;
        else if (character == '[') brackets++;
        else if (character == ']') brackets--;
    }
    for (int count = 0; count < brackets; count++) result += "]";
    for (int count = 0; count < parens; count++) result += ")";
    for (int count = 0; count < braces; count++) result += "}";
    return result;
}

DocumentIndex build_index(const std::string& uri, const std::string& text, int cursor_line) {
    DocumentIndex index;
    index.cursor_line = cursor_line + 1;
    std::string attempt = balance_source(text);
    for (int tries = 0; tries < 8 && !attempt.empty(); tries++) {
        try {
            std::string path = uri_to_path(uri);
            NodePtr program = path.empty()
                ? parse_source(attempt)
                : load_program_from_source(path, attempt, {directory_of(path), "."});
            for (const NodePtr& item : program->body) {
                index_node(item, "", "", index);
            }
            return index;
        } catch (const std::exception&) {
            size_t cut = attempt.find_last_of('\n');
            if (cut == std::string::npos) {
                break;
            }
            attempt = balance_source(attempt.substr(0, cut));
        }
    }
    return index;
}

void publish_diagnostics(const std::string& uri, const std::string& text) {
    std::vector<std::string> lines = split_lines(text);
    JsonValue diagnostics = JsonValue::array();
    std::vector<std::pair<std::string, int>> all;
    std::vector<std::string> warnings;
    try {
        std::string path = uri_to_path(uri);
        NodePtr program;
        if (!path.empty()) {
            program = load_program_from_source(path, text, {directory_of(path), "."});
        } else {
            program = parse_source(text);
        }
        compile_source(program, 0, &warnings);
    } catch (const CompileErrors& errors) {
        for (const std::string& message : errors.messages()) {
            all.push_back({message, 1});
        }
    } catch (const CompileError& error) {
        all.push_back({error.what(), 1});
    } catch (const std::exception& error) {
        all.push_back({error.what(), 1});
    }
    // an error replaces the warnings (compilation stopped before them)
    if (all.empty()) {
        for (const std::string& warning : warnings) {
            all.push_back({warning, 2});
        }
    }
    for (auto [entry, severity] : all) {
        int line = 1;
        if (entry.rfind("line ", 0) == 0) {
            size_t index = 5;
            size_t digits = index;
            while (digits < entry.size() &&
                   std::isdigit(static_cast<unsigned char>(entry[digits]))) {
                digits++;
            }
            if (digits > index) {
                line = std::atoi(entry.substr(index, digits - index).c_str());
                if (digits < entry.size() && entry[digits] == ':') {
                    entry = trim_text(entry.substr(digits + 1));
                }
            }
        }
        int line_index = line > 0 ? line - 1 : 0;
        std::string line_text = line_index < static_cast<int>(lines.size())
            ? lines[static_cast<size_t>(line_index)] : "";
        int length = static_cast<int>(line_text.size());
        // underline just the name the message quotes, not the whole line
        int start_character = 0;
        int end_character = length;
        QuotedName quoted = find_quoted_name(line_text, entry);
        if (quoted.column >= 0) {
            start_character = quoted.column;
            end_character = quoted.column + static_cast<int>(quoted.name.size());
        }
        JsonValue start = JsonValue::object();
        start.set("line", JsonValue::integer(line_index));
        start.set("character", JsonValue::integer(start_character));
        JsonValue end = JsonValue::object();
        end.set("line", JsonValue::integer(line_index));
        end.set("character", JsonValue::integer(end_character));
        JsonValue range = JsonValue::object();
        range.set("start", start);
        range.set("end", end);
        JsonValue diagnostic = JsonValue::object();
        diagnostic.set("range", range);
        diagnostic.set("severity", JsonValue::integer(severity));
        diagnostic.set("source", JsonValue::string("jaco"));
        diagnostic.set("message", JsonValue::string(entry));
        diagnostics.push(diagnostic);
    }
    JsonValue params = JsonValue::object();
    params.set("uri", JsonValue::string(uri));
    params.set("diagnostics", diagnostics);
    notify("textDocument/publishDiagnostics", params);
}

}

int run_language_server() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::map<std::string, std::string> documents;
    JsonValue message;
    while (read_message(message)) {
        std::string method = message.at("method").as_string();
        bool is_request = message.has("id");
        JsonValue id = message.at("id");
        if (method == "initialize") {
            JsonValue capabilities = JsonValue::object();
            capabilities.set("textDocumentSync", JsonValue::integer(1));
            JsonValue completion = JsonValue::object();
            JsonValue triggers = JsonValue::array();
            triggers.push(JsonValue::string("."));
            triggers.push(JsonValue::string(":"));
            triggers.push(JsonValue::string(">"));
            completion.set("triggerCharacters", triggers);
            capabilities.set("completionProvider", completion);
            capabilities.set("definitionProvider", JsonValue::boolean(true));
    capabilities.set("hoverProvider", JsonValue::boolean(true));
            capabilities.set("referencesProvider", JsonValue::boolean(true));
            capabilities.set("renameProvider", JsonValue::boolean(true));
            capabilities.set("documentFormattingProvider", JsonValue::boolean(true));
            JsonValue server_info = JsonValue::object();
            server_info.set("name", JsonValue::string("jaco"));
            server_info.set("version", JsonValue::string("0.1.0"));
            JsonValue result = JsonValue::object();
            result.set("capabilities", capabilities);
            result.set("serverInfo", server_info);
            send_response(id, result);
        } else if (method == "initialized") {
            continue;
        } else if (method == "shutdown") {
            send_response(id, JsonValue());
        } else if (method == "exit") {
            return 0;
        } else if (method == "textDocument/didOpen") {
            const JsonValue& document = message.at("params").at("textDocument");
            std::string uri = document.at("uri").as_string();
            std::string text = document.at("text").as_string();
            documents[uri] = text;
            publish_diagnostics(uri, text);
        } else if (method == "textDocument/didChange") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            const JsonValue& changes = message.at("params").at("contentChanges");
            if (!changes.items().empty()) {
                documents[uri] = changes.items().back().at("text").as_string();
                publish_diagnostics(uri, documents[uri]);
            }
        } else if (method == "textDocument/didSave") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            auto found = documents.find(uri);
            if (found != documents.end()) {
                publish_diagnostics(uri, found->second);
            }
        } else if (method == "textDocument/didClose") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            documents.erase(uri);
            JsonValue params = JsonValue::object();
            params.set("uri", JsonValue::string(uri));
            params.set("diagnostics", JsonValue::array());
            notify("textDocument/publishDiagnostics", params);
        } else if (method == "textDocument/completion") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            int line = static_cast<int>(message.at("params").at("position").at("line").as_integer());
            int character = static_cast<int>(message.at("params").at("position").at("character").as_integer());
            auto found = documents.find(uri);
            if (found == documents.end()) {
                send_response(id, JsonValue::array());
            } else {
                std::vector<std::string> lines = split_lines(found->second);
                std::string prefix_text;
                for (int index_line = 0; index_line < line && index_line < static_cast<int>(lines.size()); index_line++) {
                    prefix_text += lines[static_cast<size_t>(index_line)] + "\n";
                }
                std::string prefix;
                if (line >= 0 && line < static_cast<int>(lines.size())) {
                    const std::string& line_text = lines[static_cast<size_t>(line)];
                    size_t cut = static_cast<size_t>(std::max(character, 0));
                    prefix = line_text.substr(0, std::min(cut, line_text.size()));
                }
                prefix_text += prefix;
                DocumentIndex index = build_index(uri, prefix_text, line);
                send_response(id, completions(index, prefix, line));
            }
        } else if (method == "textDocument/definition") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            int line = static_cast<int>(message.at("params").at("position").at("line").as_integer());
            int character = static_cast<int>(message.at("params").at("position").at("character").as_integer());
            auto found = documents.find(uri);
            if (found == documents.end()) {
                send_response(id, JsonValue());
            } else {
                std::vector<std::string> lines = split_lines(found->second);
                DocumentIndex index = build_index(uri, found->second, line);
                send_response(id, definition(index, uri, lines, line, character));
            }
        } else if (method == "textDocument/references") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            int line = static_cast<int>(message.at("params").at("position").at("line").as_integer());
            int character = static_cast<int>(message.at("params").at("position").at("character").as_integer());
            auto found = documents.find(uri);
            if (found == documents.end()) {
                send_response(id, JsonValue::array());
            } else {
                std::vector<std::string> lines = split_lines(found->second);
                DocumentIndex index = build_index(uri, found->second, line);
                send_response(id, references(index, uri, lines, line, character));
            }
        } else if (method == "textDocument/rename") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            int line = static_cast<int>(message.at("params").at("position").at("line").as_integer());
            int character = static_cast<int>(message.at("params").at("position").at("character").as_integer());
            std::string new_name = message.at("params").at("newName").as_string();
            bool valid_name = !new_name.empty() &&
                (std::isalpha(static_cast<unsigned char>(new_name[0])) ||
                 new_name[0] == '_') &&
                std::all_of(new_name.begin(), new_name.end(), [](char ch) {
                    return is_word_char(ch);
                });
            auto found = documents.find(uri);
            if (!valid_name) {
                send_error(id, -32602, "'" + new_name + "' is not a valid identifier");
            } else if (found == documents.end()) {
                send_response(id, JsonValue());
            } else {
                std::vector<std::string> lines = split_lines(found->second);
                DocumentIndex index = build_index(uri, found->second, line);
                send_response(id, rename(index, uri, lines, line, character, new_name));
            }
        } else if (method == "textDocument/hover") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            int line = static_cast<int>(message.at("params").at("position").at("line").as_integer());
            int character = static_cast<int>(message.at("params").at("position").at("character").as_integer());
            auto found = documents.find(uri);
            if (found == documents.end()) {
                send_response(id, JsonValue());
            } else {
                std::vector<std::string> lines = split_lines(found->second);
                DocumentIndex index = build_index(uri, found->second, line);
                send_response(id, hover(index, lines, line, character));
            }
        } else if (method == "textDocument/formatting") {
            std::string uri = message.at("params").at("textDocument").at("uri").as_string();
            auto found = documents.find(uri);
            JsonValue edits = JsonValue::array();
            if (found != documents.end()) {
                std::string document_path = uri_to_path(uri);
                FormatOptions options = document_path.empty()
                    ? FormatOptions() : load_format_options(document_path);
                std::string formatted = format_source(found->second, options);
                if (formatted != found->second) {
                    std::vector<std::string> lines = split_lines(found->second);
                    JsonValue start = JsonValue::object();
                    start.set("line", JsonValue::integer(0));
                    start.set("character", JsonValue::integer(0));
                    JsonValue end = JsonValue::object();
                    end.set("line", JsonValue::integer(static_cast<long long>(lines.size())));
                    end.set("character", JsonValue::integer(0));
                    JsonValue range = JsonValue::object();
                    range.set("start", start);
                    range.set("end", end);
                    JsonValue edit = JsonValue::object();
                    edit.set("range", range);
                    edit.set("newText", JsonValue::string(formatted));
                    edits.push(edit);
                }
            }
            send_response(id, edits);
        } else if (is_request) {
            send_error(id, -32601, "method not supported: " + method);
        }
    }
    return 0;
}

}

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

// A light index of one document used for completions.
struct ClassInfo {
    std::string name;
    std::string parent;
    std::vector<std::pair<std::string, TypeRef>> fields;
    std::vector<std::string> methods;
};

struct DocumentIndex {
    int cursor_line = 0;
    std::set<std::string> globals;
    std::map<std::string, ClassInfo> classes;
    std::vector<std::pair<std::string, TypeRef>> locals;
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
            if (node->line <= index.cursor_line) {
                for (const Param& param : node->params) {
                    if (param.name.empty()) {
                        continue;
                    }
                    index.locals.push_back({param.name, param.type});
                }
            }
            for (const NodePtr& child : node->children) {
                index_node(child, prefix, class_context, index);
            }
            return;
        }
        case NodeKind::StructDecl:
        case NodeKind::ClassDecl: {
            ClassInfo info;
            info.name = prefix + node->name;
            info.parent = node->text;
            std::string context = class_context;
            if (index.cursor_line >= node->line && index.cursor_line <= subtree_max_line(node)) {
                context = prefix + node->name;
            }
            for (const NodePtr& member : node->children) {
                if (member->kind == NodeKind::Field && member->text != "static") {
                    info.fields.push_back({member->name, member->type});
                } else if (member->kind == NodeKind::FnDecl) {
                    info.methods.push_back(member->name);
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
            }
            return;
        case NodeKind::GlobalVar:
            index.globals.insert(prefix + node->name);
            return;
        case NodeKind::TypedefDecl:
            return;
        case NodeKind::LetStmt:
            if (node->line <= index.cursor_line) {
                index.locals.push_back({node->name, node->type});
            }
            break;
        case NodeKind::ForeachStmt:
            if (node->line <= index.cursor_line) {
                for (const std::string& name : node->names) {
                    index.locals.push_back({name, TypeRef()});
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

void add_if_matching(JsonValue& items, std::set<std::string>& seen, const std::string& name,
                     int kind, const std::string& word) {
    if (name.empty() || !starts_with(name, word) || !seen.insert(name).second) {
        return;
    }
    items.push(completion_item(name, kind));
}

std::string resolve_receiver(const DocumentIndex& index, const std::string& receiver) {
    if (receiver == "this") {
        return index.current_class;
    }
    for (auto entry = index.locals.rbegin(); entry != index.locals.rend(); ++entry) {
        if (entry->first == receiver && !entry->second.name.empty()) {
            return entry->second.name;
        }
    }
    if (index.classes.count(receiver)) {
        return receiver;
    }
    return "";
}

void add_members(const DocumentIndex& index, const std::string& class_name, JsonValue& items,
                 std::set<std::string>& seen, const std::string& word) {
    std::string current = class_name;
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        auto found = index.classes.find(current);
        if (found == index.classes.end()) {
            break;
        }
        for (const auto& field : found->second.fields) {
            add_if_matching(items, seen, field.first, 5, word);
        }
        for (const std::string& method : found->second.methods) {
            add_if_matching(items, seen, method, 2, word);
        }
        current = found->second.parent;
    }
}

bool index_resolves_to_class(const DocumentIndex& index, const std::string& path);

JsonValue completions(const DocumentIndex& index, const std::string& line_prefix) {
    JsonValue items = JsonValue::array();
    std::set<std::string> seen;
    size_t end = line_prefix.size();
    size_t start = end;
    while (start > 0 && is_word_char(line_prefix[start - 1])) {
        start--;
    }
    std::string word = line_prefix.substr(start);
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
            add_members(index, class_name, items, seen, word);
        }
        return items;
    }

    if (before.size() >= 2 && before.substr(before.size() - 2) == "::") {
        std::string path = before.substr(0, before.size() - 2);
        size_t path_start = path.size();
        while (path_start > 0 && (is_word_char(path[path_start - 1]) || path[path_start - 1] == '.')) {
            path_start--;
        }
        path = path.substr(path_start);
        std::string normalized;
        for (size_t index = 0; index < path.size(); index++) {
            if (path[index] == ':' && index + 1 < path.size() && path[index + 1] == ':') {
                normalized += '.';
                index++;
            } else {
                normalized += path[index];
            }
        }
        if (index_resolves_to_class(index, normalized)) {
            add_members(index, normalized, items, seen, word);
            return items;
        }
        std::string prefix = normalized.empty() ? "" : normalized + ".";
        for (const std::string& name : index.globals) {
            if (!starts_with(name, prefix)) {
                continue;
            }
            std::string rest = name.substr(prefix.size());
            size_t dot = rest.find('.');
            std::string segment = dot == std::string::npos ? rest : rest.substr(0, dot);
            add_if_matching(items, seen, segment, dot == std::string::npos ? 5 : 9, word);
        }
        return items;
    }

    for (auto entry = index.locals.rbegin(); entry != index.locals.rend(); ++entry) {
        add_if_matching(items, seen, entry->first, 6, word);
    }
    for (const std::string& name : index.globals) {
        size_t dot = name.rfind('.');
        std::string segment = dot == std::string::npos ? name : name.substr(dot + 1);
        add_if_matching(items, seen, segment, 3, word);
    }
    for (const auto& pair : index.classes) {
        if (pair.first.find('.') == std::string::npos) {
            add_if_matching(items, seen, pair.first, 22, word);
        }
    }
    static const char* keywords[] = {
        "fn", "struct", "class", "enum", "namespace", "import", "from", "using",
        "extern", "typedef", "return", "break", "continue", "if", "else", "while",
        "do", "for", "foreach", "in", "switch", "case", "default", "match",
        "constructor", "public", "private", "static", "mutable", "const",
        "constexpr", "as", "lambda", "true", "false", "null", "this", "super"
    };
    for (const char* keyword : keywords) {
        add_if_matching(items, seen, keyword, 14, word);
    }
    return items;
}

bool index_resolves_to_class(const DocumentIndex& index, const std::string& path) {
    if (path.empty()) {
        return false;
    }
    if (index.classes.count(path)) {
        return true;
    }
    size_t dot = path.rfind('.');
    if (dot != std::string::npos) {
        return index.classes.count(path.substr(dot + 1)) != 0;
    }
    return false;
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
    std::string message;
    int line = 1;
    try {
        std::string path = uri_to_path(uri);
        NodePtr program;
        if (!path.empty()) {
            program = load_program_from_source(path, text, {directory_of(path), "."});
        } else {
            program = parse_source(text);
        }
        compile_source(program);
    } catch (const CompileError& error) {
        message = error.what();
    } catch (const std::exception& error) {
        message = error.what();
    }
    if (!message.empty()) {
        if (message.rfind("line ", 0) == 0) {
            size_t index = 5;
            size_t digits = index;
            while (digits < message.size() &&
                   std::isdigit(static_cast<unsigned char>(message[digits]))) {
                digits++;
            }
            if (digits > index) {
                line = std::atoi(message.substr(index, digits - index).c_str());
                if (digits < message.size() && message[digits] == ':') {
                    message = trim_text(message.substr(digits + 1));
                }
            }
        }
        int line_index = line > 0 ? line - 1 : 0;
        int length = line_index < static_cast<int>(lines.size())
            ? static_cast<int>(lines[static_cast<size_t>(line_index)].size()) : 0;
        JsonValue start = JsonValue::object();
        start.set("line", JsonValue::integer(line_index));
        start.set("character", JsonValue::integer(0));
        JsonValue end = JsonValue::object();
        end.set("line", JsonValue::integer(line_index));
        end.set("character", JsonValue::integer(length));
        JsonValue range = JsonValue::object();
        range.set("start", start);
        range.set("end", end);
        JsonValue diagnostic = JsonValue::object();
        diagnostic.set("range", range);
        diagnostic.set("severity", JsonValue::integer(1));
        diagnostic.set("source", JsonValue::string("jaco"));
        diagnostic.set("message", JsonValue::string(message));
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
                send_response(id, completions(index, prefix));
            }
        } else if (is_request) {
            send_error(id, -32601, "method not supported: " + method);
        }
    }
    return 0;
}

}

#include "jaco/Lsp.hpp"

#include <cctype>
#include <cstdlib>
#include <iostream>
#include <map>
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
        } else if (is_request) {
            send_error(id, -32601, "method not supported: " + method);
        }
    }
    return 0;
}

}

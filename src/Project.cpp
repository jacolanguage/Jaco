#include "jaco/Project.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>

#include "jaco/Lexer.hpp"
#include "jaco/Parser.hpp"
#include "jaco/Toml.hpp"

namespace Jaco {

namespace {

enum class JsonKind { Null, Bool, Number, String, Array, Object };

struct JsonValue {
    JsonKind kind_value = JsonKind::Null;
    bool bool_value = false;
    double number_value = 0;
    std::string string_data;
    std::vector<JsonValue> array_data;
    std::map<std::string, JsonValue> object_data;
};

class JsonParser {
public:
    explicit JsonParser(const std::string& text_value) : text(text_value) {}

    JsonValue parse() {
        skip();
        JsonValue result = parse_value();
        skip();
        return result;
    }

private:
    const std::string& text;
    size_t position = 0;

    void skip() {
        while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position]))) {
            position++;
        }
    }

    char peek() const {
        return position < text.size() ? text[position] : '\0';
    }

    JsonValue parse_value() {
        skip();
        char c = peek();
        if (c == '{') return parse_object();
        if (c == '[') return parse_array();
        if (c == '"') {
            JsonValue result;
            result.kind_value = JsonKind::String;
            result.string_data = parse_string();
            return result;
        }
        if (text.compare(position, 4, "true") == 0) {
            position += 4;
            JsonValue result;
            result.kind_value = JsonKind::Bool;
            result.bool_value = true;
            return result;
        }
        if (text.compare(position, 5, "false") == 0) {
            position += 5;
            JsonValue result;
            result.kind_value = JsonKind::Bool;
            result.bool_value = false;
            return result;
        }
        if (text.compare(position, 4, "null") == 0) {
            position += 4;
            return JsonValue();
        }
        return parse_number();
    }

    JsonValue parse_object() {
        JsonValue result;
        result.kind_value = JsonKind::Object;
        position++;
        skip();
        if (peek() == '}') { position++; return result; }
        while (true) {
            skip();
            std::string key = parse_string();
            skip();
            if (peek() != ':') throw CompileError("invalid project JSON: expected ':'");
            position++;
            result.object_data[key] = parse_value();
            skip();
            if (peek() == ',') { position++; continue; }
            if (peek() == '}') { position++; break; }
            throw CompileError("invalid project JSON: expected ',' or '}'");
        }
        return result;
    }

    JsonValue parse_array() {
        JsonValue result;
        result.kind_value = JsonKind::Array;
        position++;
        skip();
        if (peek() == ']') { position++; return result; }
        while (true) {
            result.array_data.push_back(parse_value());
            skip();
            if (peek() == ',') { position++; continue; }
            if (peek() == ']') { position++; break; }
            throw CompileError("invalid project JSON: expected ',' or ']'");
        }
        return result;
    }

    std::string parse_string() {
        if (peek() != '"') throw CompileError("invalid project JSON: expected string");
        position++;
        std::string result;
        while (position < text.size() && text[position] != '"') {
            char c = text[position++];
            if (c == '\\' && position < text.size()) {
                char next = text[position++];
                switch (next) {
                    case 'n': result += '\n'; break;
                    case 't': result += '\t'; break;
                    case 'r': result += '\r'; break;
                    default: result += next; break;
                }
            } else {
                result += c;
            }
        }
        if (position >= text.size()) throw CompileError("invalid project JSON: unterminated string");
        position++;
        return result;
    }

    JsonValue parse_number() {
        size_t start = position;
        while (position < text.size() &&
               (std::isdigit(static_cast<unsigned char>(text[position])) || text[position] == '-' ||
                text[position] == '+' || text[position] == '.' || text[position] == 'e' || text[position] == 'E')) {
            position++;
        }
        if (start == position) throw CompileError("invalid project JSON: expected value");
        JsonValue result;
        result.kind_value = JsonKind::Number;
        result.number_value = std::strtod(text.substr(start, position - start).c_str(), nullptr);
        return result;
    }
};

std::string json_string(const JsonValue& object, const std::string& key, const std::string& fallback) {
    auto found = object.object_data.find(key);
    if (found == object.object_data.end() || found->second.kind_value != JsonKind::String) {
        return fallback;
    }
    return found->second.string_data;
}

std::vector<std::string> search_roots(const std::string& current_file,
                                     const std::vector<std::string>& source_directories) {
    std::vector<std::string> roots;
    auto add_root = [&roots](std::string directory) {
        std::filesystem::path current = std::filesystem::absolute(directory);
        while (true) {
            std::string text = current.string();
            if (std::find(roots.begin(), roots.end(), text) == roots.end()) {
                roots.push_back(text);
            }
            if (!current.has_parent_path() || current.parent_path() == current) {
                break;
            }
            current = current.parent_path();
        }
    };
    add_root(directory_of(current_file));
    for (const std::string& directory : source_directories) {
        add_root(directory);
    }
    add_root(".");
    return roots;
}

std::string resolve_module_path(const std::string& import_path, const std::string& current_file,
                              const std::vector<std::string>& source_directories) {
    std::string with_extension = import_path;
    if (with_extension.size() < 3 || with_extension.substr(with_extension.size() - 3) != ".ja") {
        with_extension += ".ja";
    }
    for (const std::string& root : search_roots(current_file, source_directories)) {
        std::string candidate = join_path(root, with_extension);
        if (std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    throw CompileError("cannot find imported module '" + import_path + "' (looked for " + with_extension + ")");
}

std::string resolve_directory(const std::string& relative, const std::string& current_file,
                              const std::vector<std::string>& source_directories) {
    for (const std::string& root : search_roots(current_file, source_directories)) {
        std::string candidate = join_path(root, relative);
        if (std::filesystem::is_directory(candidate)) {
            return candidate;
        }
    }
    throw CompileError("cannot find imported directory '" + relative + "'");
}

NodePtr load_module(const std::string& path, const std::vector<std::string>& source_directories,
                   std::set<std::string>& loaded);
NodePtr load_module_from_source(const std::string& path, const std::string& source,
                                const std::vector<std::string>& source_directories,
                                std::set<std::string>& loaded);

NodePtr load_module(const std::string& path, const std::vector<std::string>& source_directories,
                   std::set<std::string>& loaded) {
    std::string canonical = std::filesystem::absolute(path).lexically_normal().string();
    if (loaded.count(canonical)) {
        return make_node(NodeKind::Program);
    }
    loaded.insert(canonical);
    return load_module_from_source(path, read_text_file(path), source_directories, loaded);
}

NodePtr load_module_from_source(const std::string& path, const std::string& source,
                                const std::vector<std::string>& source_directories,
                                std::set<std::string>& loaded) {
    NodePtr program = parse_source(source, path);
    std::vector<NodePtr> imported_items;
    auto import_file = [&](const std::string& file_path) {
        NodePtr imported = load_module(file_path, source_directories, loaded);
        imported_items.insert(imported_items.end(), imported->body.begin(), imported->body.end());
    };
    for (const NodePtr& item : program->body) {
        if (item->kind != NodeKind::Import) {
            continue;
        }
        if (item->flag) {
            std::string directory = resolve_directory(item->text, path, source_directories);
            std::vector<std::string> files;
            for (const auto& entry : std::filesystem::directory_iterator(directory)) {
                if (entry.is_regular_file() && entry.path().extension() == ".ja") {
                    files.push_back(entry.path().string());
                }
            }
            std::sort(files.begin(), files.end());
            for (const std::string& file : files) {
                import_file(file);
            }
        } else if (!item->names.empty()) {
            for (const std::string& name : item->names) {
                import_file(resolve_module_path(item->text + "/" + name, path, source_directories));
            }
        } else {
            import_file(resolve_module_path(item->text, path, source_directories));
        }
    }
    std::vector<NodePtr> combined = imported_items;
    combined.insert(combined.end(), program->body.begin(), program->body.end());
    program->body = combined;
    return program;
}

}

ProjectConfig load_project(const std::string& path) {
    ProjectConfig config;
    std::string text = read_text_file(path);
    bool is_toml = path.size() >= 5 && path.substr(path.size() - 5) == ".toml";
    if (is_toml) {
        TomlValue root = parse_toml(text);
        const TomlValue* package = root.find("package");
        const TomlValue& table = package && package->is_table() ? *package : root;
        auto text_field = [&table](const std::string& key, const std::string& fallback) {
            const TomlValue* found = table.find(key);
            return found && found->is_string() ? found->as_string() : fallback;
        };
        config.name = text_field("name", config.name);
        config.version = text_field("version", config.version);
        config.kind = text_field("kind", config.kind);
        config.main = text_field("main", config.main);
        config.output = text_field("output", config.output);
        config.target = text_field("target", config.target);
        config.bin_output = text_field("bin_output", config.bin_output);
        config.obj_output = text_field("obj_output", config.obj_output);
        config.bc_output = text_field("bc_output", config.bc_output);
        auto is_string_field = [&table](const std::string& key) {
            const TomlValue* found = table.find(key);
            return found && found->is_string();
        };
        config.output_set = is_string_field("output");
        config.bin_output_set = is_string_field("bin_output");
        config.obj_output_set = is_string_field("obj_output");
        config.bc_output_set = is_string_field("bc_output");
        config.repository = text_field("repository", config.repository);
        config.description = text_field("description", config.description);
        config.license = text_field("license", config.license);
        const TomlValue* targets = table.find("targets");
        if (targets && targets->is_array()) {
            for (const TomlValue& entry : targets->items()) {
                if (entry.is_string()) {
                    config.targets.push_back(entry.as_string());
                }
            }
        }
        const TomlValue* sources = table.find("sources");
        if (sources && sources->is_array()) {
            for (const TomlValue& entry : sources->items()) {
                if (entry.is_string()) {
                    config.sources.push_back(entry.as_string());
                }
            }
        }
        const TomlValue* dependencies = root.find("dependencies");
        if (dependencies && dependencies->is_table()) {
            for (const auto& entry : dependencies->fields()) {
                DependencyConfig dependency;
                dependency.name = entry.first;
                if (entry.second.is_string()) {
                    dependency.version = entry.second.as_string();
                } else if (entry.second.is_table()) {
                    auto field = [&entry](const std::string& key) {
                        const TomlValue* found = entry.second.find(key);
                        return found && found->is_string() ? found->as_string() : std::string();
                    };
                    dependency.version = field("version");
                    dependency.path = field("path");
                    dependency.git = field("git");
                    dependency.tag = field("tag");
                    dependency.branch = field("branch");
                }
                config.dependencies.push_back(dependency);
            }
        }
        const TomlValue* registry = root.find("registry");
        if (registry && registry->is_table()) {
            const TomlValue* index = registry->find("index");
            if (index && index->is_string()) {
                config.registry_index = index->as_string();
            }
        }
        config.test_dir = text_field("test_dir", config.test_dir);
        config.install_dir = text_field("install_dir", config.install_dir);
        const TomlValue* hooks = root.find("hooks");
        if (hooks && hooks->is_table()) {
            auto hook = [hooks](const std::string& key) {
                const TomlValue* found = hooks->find(key);
                return found && found->is_string() ? found->as_string() : std::string();
            };
            config.pre_build = hook("pre_build");
            config.post_build = hook("post_build");
        }
        const TomlValue* profiles = root.find("profiles");
        if (profiles && profiles->is_table()) {
            for (const auto& entry : profiles->fields()) {
                if (!entry.second.is_table()) {
                    continue;
                }
                ProfileConfig profile;
                profile.name = entry.first;
                auto field = [&entry](const std::string& key) {
                    const TomlValue* found = entry.second.find(key);
                    return found && found->is_string() ? found->as_string() : std::string();
                };
                profile.optimization = field("optimization");
                profile.bin_output = field("bin_output");
                profile.obj_output = field("obj_output");
                profile.bc_output = field("bc_output");
                const TomlValue* targets = entry.second.find("targets");
                if (targets && targets->is_array()) {
                    for (const TomlValue& item : targets->items()) {
                        if (item.is_string()) {
                            profile.targets.push_back(item.as_string());
                        }
                    }
                }
                config.profiles[entry.first] = profile;
            }
        }
        const TomlValue* workspace = root.find("workspace");
        if (workspace && workspace->is_table()) {
            const TomlValue* members = workspace->find("members");
            if (members && members->is_array()) {
                for (const TomlValue& item : members->items()) {
                    if (item.is_string()) {
                        config.workspace_members.push_back(item.as_string());
                    }
                }
            }
        }
    } else {
        JsonParser Parser(text);
        JsonValue root = Parser.parse();
        if (root.kind_value != JsonKind::Object) {
            throw CompileError("project file must contain a JSON object");
        }
        config.name = json_string(root, "name", config.name);
        config.version = json_string(root, "version", config.version);
        config.main = json_string(root, "main", config.main);
        config.output = json_string(root, "output", config.output);
        config.output_set = root.object_data.find("output") != root.object_data.end();
        config.target = json_string(root, "target", config.target);
        config.kind = json_string(root, "kind", config.kind);
        auto sources = root.object_data.find("sources");
        if (sources != root.object_data.end() && sources->second.kind_value == JsonKind::Array) {
            for (const JsonValue& entry : sources->second.array_data) {
                if (entry.kind_value == JsonKind::String) {
                    config.sources.push_back(entry.string_data);
                }
            }
        }
    }
    if (config.sources.empty()) {
        config.sources.push_back(directory_of(path));
    }
    return config;
}

std::vector<std::string> dependency_sources(const ProjectConfig& config,
                                           const std::string& manifest_directory) {
    std::vector<std::string> result;
    for (const DependencyConfig& dependency : config.dependencies) {
        std::string root;
        if (!dependency.path.empty()) {
            root = dependency.path;
            if (!std::filesystem::path(root).is_absolute()) {
                root = join_path(manifest_directory, root);
            }
        } else if (!dependency.git.empty()) {
            root = join_path(join_path(manifest_directory, "deps"), dependency.name);
            if (!std::filesystem::is_directory(root)) {
                throw CompileError("dependency '" + dependency.name +
                                   "' is not fetched yet; run `jaco fetch`");
            }
        } else {
            throw CompileError("dependency '" + dependency.name +
                               "' needs a path or git source (there is no package registry yet)");
        }
        if (!std::filesystem::is_directory(root)) {
            throw CompileError("dependency '" + dependency.name + "' is not at '" + root + "'");
        }
        result.push_back(root);
        result.push_back(join_path(root, "src"));
    }
    return result;
}

NodePtr load_program(const std::string& path, const std::vector<std::string>& source_directories) {
    std::set<std::string> loaded;
    return load_module(path, source_directories, loaded);
}

NodePtr load_program_from_source(const std::string& path, const std::string& source,
                                 const std::vector<std::string>& source_directories) {
    std::set<std::string> loaded;
    loaded.insert(std::filesystem::absolute(path).lexically_normal().string());
    return load_module_from_source(path, source, source_directories, loaded);
}

}

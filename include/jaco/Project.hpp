#pragma once

#include <string>
#include <vector>

#include "jaco/Ast.hpp"

namespace Jaco {

// One entry of [dependencies] in jaco.toml. A dependency is either a local
// path, a git checkout, or (when only a version is given) a registry package,
// which the mini package manager cannot resolve yet.
struct DependencyConfig {
    std::string name;
    std::string version;
    std::string path;
    std::string git;
    std::string tag;
    std::string branch;
};

struct ProjectConfig {
    std::string name = "JacoApp";
    std::string version = "0.1.0";
    std::string main = "src/Main.ja";
    std::vector<std::string> sources;
    std::string output = "build";
    std::string target = "vm";
    // where each artifact goes; empty means <output>/dist, <output>/obj and
    // <output> itself
    std::string bin_output;
    std::string obj_output;
    std::string bc_output;
    // everything listed here is built (llvm and/or bytecode); `target` is the
    // old single-target setting still honored when this is empty
    std::vector<std::string> targets;
    std::vector<DependencyConfig> dependencies;
    // where `jaco add <name>` looks a package up: a directory of <name>.toml
    // files, or a git URL cloned into deps/.index ([registry] index)
    std::string registry_index;
};

// Reads a jaco.toml manifest (or a legacy Project.japroj JSON one).
ProjectConfig load_project(const std::string& path);
// Module search directories contributed by the dependencies of a manifest.
std::vector<std::string> dependency_sources(const ProjectConfig& config,
                                           const std::string& manifest_directory);
NodePtr load_program(const std::string& path, const std::vector<std::string>& source_directories);
// Like load_program, but uses `source` for the root file (an unsaved editor buffer).
NodePtr load_program_from_source(const std::string& path, const std::string& source,
                                 const std::vector<std::string>& source_directories);

}

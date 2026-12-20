#pragma once

#include <map>
#include <string>
#include <vector>

#include "jaco/Ast.hpp"

namespace Jaco {

// One entry of [dependencies] in jaco.toml. A dependency is either a local
// path, a git checkout, or (when only a version is given) a registry package,
// which the package manager resolves through the registry index.
struct DependencyConfig {
    std::string name;
    std::string version;
    std::string path;
    std::string git;
    std::string tag;
    std::string branch;
};

// [profiles.<name>]: overrides applied when the profile is selected
// (`jaco build --release` or `--profile <name>`)
struct ProfileConfig {
    std::string name;
    std::string optimization;              // LLVM optimization level
    std::vector<std::string> targets;       // replaces [package] targets
    std::string bin_output;
    std::string obj_output;
    std::string bc_output;
};

struct ProjectConfig {
    std::string name = "JacoApp";
    std::string version = "0.1.0";
    std::string main = "source/main.ja";
    // "exe" (default), "static" or "shared": a library has no program entry
    // and builds an archive or a shared library instead of an executable
    std::string kind = "exe";
    bool is_library() const { return kind == "static" || kind == "shared"; }
    std::vector<std::string> sources;
    std::string output = "build";
    std::string target = "vm";
    // where each artifact goes; empty means <output>/dist, <output>/obj and
    // <output> itself
    std::string bin_output;
    std::string obj_output;
    std::string bc_output;
    // whether the manifest set the key explicitly; a workspace member only
    // inherits the root's build directories when it has its own defaults
    bool output_set = false;
    bool bin_output_set = false;
    bool obj_output_set = false;
    bool bc_output_set = false;
    // everything listed here is built (llvm and/or bytecode); `target` is the
    // old single-target setting still honored when this is empty
    std::vector<std::string> targets;
    std::vector<DependencyConfig> dependencies;
    // where `jaco add <name>` looks a package up: a directory of <name>.toml
    // files, or a git URL cloned into deps/.index ([registry] index)
    std::string registry_index;
    // [hooks] shell commands around a real build (skipped when up to date)
    std::string pre_build;
    std::string post_build;
    // [profiles.<name>]
    std::map<std::string, ProfileConfig> profiles;
    // [workspace] members: directories with their own manifests that
    // `jaco build` builds too
    std::vector<std::string> workspace_members;
    // where `jaco test` looks for *.ja and `jaco install` puts executables
    std::string test_dir = "tests";
    std::string install_dir;
    // [package] metadata for the registry index (`jaco publish`)
    std::string repository;
    std::string description;
    std::string license;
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

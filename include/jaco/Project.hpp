#pragma once

#include <string>
#include <vector>

#include "jaco/Ast.hpp"

namespace Jaco {

struct ProjectConfig {
    std::string name = "JacoApp";
    std::string version = "0.1.0";
    std::string main = "src/Main.ja";
    std::vector<std::string> sources;
    std::string output = "build";
    std::string target = "vm";
};

ProjectConfig load_project(const std::string& path);
NodePtr load_program(const std::string& path, const std::vector<std::string>& source_directories);
// Like load_program, but uses `source` for the root file (an unsaved editor buffer).
NodePtr load_program_from_source(const std::string& path, const std::string& source,
                                 const std::vector<std::string>& source_directories);

}

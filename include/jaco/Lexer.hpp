#pragma once

#include <string>
#include <utility>
#include <vector>

#include "jaco/Common.hpp"

namespace Jaco {

enum class TokenKind {
    Eof, Identifier, Int, Float, String, Symbol
};

struct Token {
    TokenKind kind = TokenKind::Eof;
    std::string text;
    __int128 int_value = 0;
    double float_value = 0;
    int line = 1;
    int column = 1;
};

std::string preprocess(const std::string& source);
std::vector<Token> tokenize(const std::string& source);

// `-Dname[=value]` from the command line: applied by every preprocess call
// (the value defaults to 1). The CLI sets these once at startup.
void add_preprocessor_define(const std::string& name, const std::string& value);
void clear_preprocessor_defines();
std::vector<std::pair<std::string, std::string>> preprocessor_defines();

}

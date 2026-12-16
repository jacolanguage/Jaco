#pragma once

#include <string>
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

}

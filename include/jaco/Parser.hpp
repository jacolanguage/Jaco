#pragma once

#include "jaco/Ast.hpp"
#include "jaco/Lexer.hpp"

#include <set>

namespace Jaco {

class Parser {
public:
    explicit Parser(std::vector<Token> tokens, std::string source_path = "");

    NodePtr parse_program();

private:
    std::vector<Token> tokens;
    size_t position = 0;
    std::string source_file;
    int colon_member_suppression = 0;
    std::set<std::string> known_types;
    std::set<std::string> class_types;

    const Token& current() const;
    const Token& peek(size_t offset) const;
    bool at_end() const;
    Token advance();
    bool check(const std::string& text) const;
    bool check_kind(TokenKind kind) const;
    bool match(const std::string& text);
    Token expect(const std::string& text, const std::string& what);
    std::string expect_identifier(const std::string& what);
    [[noreturn]] void error(const std::string& message) const;

    NodePtr parse_item();
    NodePtr parse_import();
    NodePtr parse_using_directive();
    NodePtr parse_extern();
    NodePtr parse_extern_declaration(const std::string& library, const std::string& import_library);
    NodePtr parse_namespace();
    NodePtr parse_function();
    NodePtr parse_struct();
    NodePtr parse_class();
    NodePtr parse_interface();
    NodePtr parse_enum();
    NodePtr parse_typedef();
    NodePtr parse_let_core(bool top_level, bool consume_semicolon = true);
    NodePtr parse_block();
    NodePtr parse_statement();
    NodePtr parse_if();
    NodePtr parse_while();
    NodePtr parse_do_while();
    NodePtr parse_for();
    NodePtr parse_foreach(bool keyword);
    NodePtr parse_switch();
    NodePtr parse_match(bool as_expression = false);
    NodePtr parse_return();
    NodePtr parse_condition();
    NodePtr parse_body();
    Param parse_param();
    std::vector<Param> parse_params();
    TypeRef parse_type();
    std::vector<std::string> parse_generic_params();
    void expect_generic_close();
    void collect_known_types();
    bool cast_ahead();
    static bool starts_expression(const Token& token);

    NodePtr parse_expression();
    NodePtr parse_assignment();
    NodePtr parse_ternary();
    NodePtr parse_logical_or();
    NodePtr parse_logical_and();
    NodePtr parse_bitwise_or();
    NodePtr parse_bitwise_xor();
    NodePtr parse_bitwise_and();
    NodePtr parse_equality();
    NodePtr parse_comparison();
    NodePtr parse_range();
    NodePtr parse_shift();
    NodePtr parse_additive();
    NodePtr parse_multiplicative();
    NodePtr parse_unary();
    NodePtr parse_cast();
    NodePtr parse_postfix();
    NodePtr parse_primary();
    NodePtr parse_array_literal();
    NodePtr parse_object_literal();

    bool looks_like_variable_declaration();
    NodePtr parse_variable_declaration(bool top_level, bool consume_semicolon = true);
    NodePtr parse_declarator_init(const TypeRef& type);
    NodePtr parse_paren_init(const TypeRef& type);
    NodePtr parse_brace_init(const TypeRef& type);
    NodePtr make_default_init(const TypeRef& type);
    bool object_literal_ahead() const;
};

NodePtr parse_source(const std::string& source, const std::string& source_path = "");

}

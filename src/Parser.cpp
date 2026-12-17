#include "jaco/Parser.hpp"

#include <algorithm>
#include <set>

namespace Jaco {

namespace {

const std::set<std::string>& reserved_words() {
    static const std::set<std::string> words = {
        "if", "else", "while", "do", "for", "foreach", "in", "switch", "case", "default",
        "match", "return", "break", "continue", "let", "var", "const", "fn", "struct",
        "class", "enum", "typedef", "namespace", "import", "true", "false", "null",
        "this", "super", "as", "static", "constructor"
    };
    return words;
}

bool IsPrimitiveTypeName(const std::string& Name) {
    static const std::set<std::string> Names = {
        "i1", "i2", "i4", "i8", "i16", "i32", "i64", "i128",
        "u1", "u2", "u4", "u8", "u16", "u32", "u64", "u128",
        "f16", "f32", "f64", "bool", "char", "string", "void", "any", "auto"
    };
    return Names.count(Name) > 0;
}

}

Parser::Parser(std::vector<Token> tokens_value, std::string source_path)
    : tokens(std::move(tokens_value)), source_file(std::move(source_path)) {}

const Token& Parser::current() const {
    return tokens[position];
}

const Token& Parser::peek(size_t offset) const {
    size_t index = position + offset;
    if (index >= tokens.size()) {
        index = tokens.size() - 1;
    }
    return tokens[index];
}

bool Parser::at_end() const {
    return current().kind == TokenKind::Eof;
}

Token Parser::advance() {
    Token result = current();
    if (!at_end()) {
        position++;
    }
    return result;
}

bool Parser::check(const std::string& text) const {
    const Token& tok = current();
    return (tok.kind == TokenKind::Identifier || tok.kind == TokenKind::Symbol) && tok.text == text;
}

bool Parser::check_kind(TokenKind kind) const {
    return current().kind == kind;
}

bool Parser::match(const std::string& text) {
    if (check(text)) {
        advance();
        return true;
    }
    return false;
}

Token Parser::expect(const std::string& text, const std::string& what) {
    if (!check(text)) {
        error("expected " + what + ", got '" + current().text + "'");
    }
    return advance();
}

std::string Parser::expect_identifier(const std::string& what) {
    if (!check_kind(TokenKind::Identifier)) {
        error("expected " + what + ", got '" + current().text + "'");
    }
    return advance().text;
}

void Parser::error(const std::string& message) const {
    throw CompileError("line " + std::to_string(current().line) + ", column " +
                       std::to_string(current().column) + ": " + message);
}

NodePtr Parser::parse_program() {
    collect_known_types();
    NodePtr program = make_node(NodeKind::Program, 1);
    while (!at_end()) {
        if (match(";")) {
            continue;
        }
        NodePtr item = parse_item();
        if (item->kind == NodeKind::Block && (item->text == "declarators" || item->text == "extern")) {
            for (const NodePtr& declaration : item->body) {
                program->body.push_back(declaration);
            }
        } else {
            program->body.push_back(item);
        }
    }
    return program;
}

NodePtr Parser::parse_item() {
    int line = current().line;
    if (check("export") && peek(1).text == "fn") {
        advance();
        NodePtr function = parse_function();
        function->text = function->text.empty() ? "export" : "export " + function->text;
        return function;
    }
    if (check("static") || check("volatile")) {
        advance();
        return parse_item();
    }
    if (check("extern")) {
        return parse_extern();
    }
    if (check("using")) {
        return parse_using_directive();
    }
    if (check("import") || check("from")) {
        return parse_import();
    }
    if (check("namespace")) {
        return parse_namespace();
    }
    if (check("fn")) {
        return parse_function();
    }
    if (check_kind(TokenKind::Identifier) && !reserved_words().count(current().text)) {
        size_t save = position;
        try {
            TypeRef leading = parse_type();
            bool has_fn = match("fn");
            if (has_fn || check_kind(TokenKind::Identifier)) {
                std::string name = expect_identifier("function name");
                std::vector<std::string> generics;
                if (check("<")) {
                    generics = parse_generic_params();
                }
                std::vector<Param> params = parse_params();
                for (const Param& parameter : params) {
                    if (!parameter.type.name.empty() && !known_types.count(parameter.type.name)) {
                        throw CompileError("not a type");
                    }
                }
                TypeRef trailing;
                if (match("->")) {
                    trailing = parse_type();
                }
                NodePtr function = make_node(NodeKind::FnDecl, line);
                function->name = name;
                function->params = params;
                function->type = trailing.name.empty() ? leading : trailing;
                function->names = generics;
                if (check("{")) {
                    function->children.push_back(parse_block());
                } else {
                    match(";");
                    function->flag = true;
                    function->children.push_back(make_node(NodeKind::Block, line));
                }
                return function;
            }
            position = save;
        } catch (const CompileError&) {
            position = save;
        }
    }
    if (check("struct")) {
        return parse_struct();
    }
    if (check("class")) {
        return parse_class();
    }
    if (check("interface") || check("trait")) {
        return parse_interface();
    }
    if (check("enum")) {
        return parse_enum();
    }
    if (check("typedef")) {
        return parse_typedef();
    }
    if (check("let") || check("var") || check("const") || check("constexpr")) {
        return parse_let_core(true);
    }
    if (looks_like_variable_declaration()) {
        return parse_variable_declaration(true);
    }
    (void)line;
    return parse_statement();
}

NodePtr Parser::parse_import() {
    int line = current().line;
    bool is_wildcard = false;
    std::vector<std::string> names;
    std::string path;
    std::string alias;
    if (check("from")) {
        advance();
        if (check_kind(TokenKind::String)) {
            path = advance().text;
        } else {
            path = expect_identifier("module path");
            while (match("/")) {
                path += "/" + expect_identifier("module path segment");
            }
        }
        expect("import", "'import'");
        if (match("{")) {
            while (!check("}")) {
                names.push_back(expect_identifier("imported module"));
                if (!match(",")) {
                    break;
                }
            }
            expect("}", "'}'");
        } else if (match("*")) {
            is_wildcard = true;
        } else {
            names.push_back(expect_identifier("imported module"));
        }
    } else {
        expect("import", "'import'");
        if (check_kind(TokenKind::String)) {
            path = advance().text;
        } else {
            path = expect_identifier("module path");
            while (match("/")) {
                if (check("*")) {
                    advance();
                    is_wildcard = true;
                    break;
                }
                path += "/" + expect_identifier("module path segment");
            }
        }
        if (match("as")) {
            alias = expect_identifier("import alias");
        }
    }
    match(";");
    NodePtr import = make_node(NodeKind::Import, line);
    import->text = path;
    import->name = alias;
    import->names = names;
    import->flag = is_wildcard;
    return import;
}

NodePtr Parser::parse_using_directive() {
    int line = current().line;
    expect("using", "'using'");
    expect("namespace", "'namespace'");
    std::string name = expect_identifier("namespace name");
    while (match("::") || match(".") || match(":")) {
        name += "." + expect_identifier("namespace name");
    }
    match(";");
    NodePtr node = make_node(NodeKind::UsingDirective, line);
    node->name = name;
    return node;
}

NodePtr Parser::parse_extern_declaration(const std::string& library, const std::string& import_library) {
    int line = current().line;
    TypeRef return_type = parse_type();
    std::string name = expect_identifier("function name");
    std::vector<Param> params = parse_params();
    match(";");
    NodePtr fn = make_node(NodeKind::FnDecl, line);
    fn->name = name;
    fn->params = params;
    fn->type = return_type;
    fn->text = library;
    fn->import_library = import_library;
    fn->source_file = source_file;
    fn->flag = true;
    fn->children.push_back(make_node(NodeKind::Block, line));
    return fn;
}

NodePtr Parser::parse_extern() {
    int line = current().line;
    expect("extern", "'extern'");
    if (check_kind(TokenKind::String)) {
        advance();
    }
    std::string library;
    std::string import_library;
    if (match("from")) {
        if (check_kind(TokenKind::String)) {
            library = advance().text;
        } else {
            library = expect_identifier("library name");
        }
    }
    if (match("using")) {
        if (check_kind(TokenKind::String)) {
            import_library = advance().text;
        } else {
            import_library = expect_identifier("import library");
        }
    }
    NodePtr block = make_node(NodeKind::Block, line);
    block->text = "extern";
    if (match("{")) {
        while (!match("}")) {
            if (at_end()) {
                error("unterminated extern block");
            }
            if (match(";")) {
                continue;
            }
            block->body.push_back(parse_extern_declaration(library, import_library));
        }
    } else {
        block->body.push_back(parse_extern_declaration(library, import_library));
    }
    return block;
}

NodePtr Parser::parse_namespace() {    int line = current().line;
    expect("namespace", "'namespace'");
    std::string name = expect_identifier("namespace name");
    while (match(".") || match("::")) {
        name += "." + expect_identifier("namespace name");
    }
    expect("{", "'{'");
    NodePtr namespace_ = make_node(NodeKind::Namespace, line);
    namespace_->name = name;
    while (!match("}")) {
        if (at_end()) {
            error("unterminated namespace");
        }
        if (match(";")) {
            continue;
        }
        namespace_->body.push_back(parse_item());
    }
    return namespace_;
}

std::vector<std::string> Parser::parse_generic_params() {
    std::vector<std::string> names;
    expect("<", "'<'");
    while (!check(">")) {
        names.push_back(expect_identifier("generic parameter"));
        if (match(":")) {
            parse_type();
        }
        if (!match(",")) {
            break;
        }
    }
    expect(">", "'>'");
    return names;
}

NodePtr Parser::parse_function() {
    int line = current().line;
    expect("fn", "'fn'");
    std::string name;
    if (check("operator")) {
        advance();
        static const std::set<std::string> overloadable = {
            "+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">="
        };
        if (current().kind != TokenKind::Symbol || !overloadable.count(current().text)) {
            error("expected one of + - * / % == != < <= > >= after 'operator'");
        }
        name = "operator" + advance().text;
    } else {
        name = expect_identifier("function name");
    }
    std::vector<std::string> generics;
    if (check("<")) {
        generics = parse_generic_params();
    }
    std::vector<Param> params = parse_params();
    bool is_const_method = match("const");
    TypeRef return_type;
    if (match("->")) {
        return_type = parse_type();
    } else {
        error("function '" + name + "' needs a return type (use -> void, -> i32, ...)");
    }
    if (check(";")) {
        advance();
        NodePtr prototype = make_node(NodeKind::FnDecl, line);
        prototype->name = name;
        prototype->params = params;
        prototype->type = return_type;
        prototype->names = generics;
        prototype->flag = true;
        prototype->children.push_back(make_node(NodeKind::Block, line));
        return prototype;
    }
    NodePtr body;
    if (check("{")) {
        body = parse_block();
    } else {
        NodePtr single = parse_statement();
        body = make_node(NodeKind::Block, line);
        body->body.push_back(single);
    }
    NodePtr fn = make_node(NodeKind::FnDecl, line);
    fn->name = name;
    fn->params = params;
    fn->type = return_type;
    fn->names = generics;
    fn->text = is_const_method ? "const" : "";
    fn->children.push_back(body);
    return fn;
}

NodePtr Parser::parse_struct() {
    int line = current().line;
    expect("struct", "'struct'");
    std::string name = expect_identifier("struct name");
    std::vector<std::string> generics;
    if (check("<")) {
        generics = parse_generic_params();
    }
    expect("{", "'{'");
    NodePtr struct_ = make_node(NodeKind::StructDecl, line);
    struct_->name = name;
    struct_->names = generics;
    while (!match("}")) {
        if (at_end()) {
            error("unterminated struct");
        }
        if (match(";")) {
            continue;
        }
        if (check("fn") || check("constructor")) {
            error("structs are data-only; use a class for methods and constructors");
        }
        bool is_mutable = match("mutable");
        int field_line = current().line;
        TypeRef field_type = parse_type();
        while (true) {
            std::string field_name = expect_identifier("field name");
            NodePtr field = make_node(NodeKind::Field, field_line);
            field->type = field_type;
            field->name = field_name;
            field->flag = is_mutable;
            if (match("=")) {
                field->children.push_back(parse_expression());
            }
            struct_->children.push_back(field);
            if (!match(",")) {
                break;
            }
        }
        match(";");
    }
    return struct_;
}

NodePtr Parser::parse_class() {
    int line = current().line;
    expect("class", "'class'");
    std::string name = expect_identifier("class name");
    std::vector<std::string> generics;
    if (check("<")) {
        generics = parse_generic_params();
    }
    std::string parent;
    if (match(":")) {
        TypeRef parent_type = parse_type();
        parent = parent_type.name;
    }
    expect("{", "'{'");
    NodePtr class_ = make_node(NodeKind::ClassDecl, line);
    class_->name = name;
    class_->text = parent;
    class_->names = generics;
    std::string section_visibility = "public";
    while (!match("}")) {
        if (at_end()) {
            error("unterminated class");
        }
        if (match(";")) {
            continue;
        }
        std::string visibility = section_visibility;
        if (check("private") || check("public")) {
            std::string seen = advance().text;
            if (match(":")) {
                section_visibility = seen;
                continue;
            }
            visibility = seen;
        }
        bool is_static = match("static");
        if (check(name) && peek(1).text == "(") {
            int c_line = current().line;
            advance();
            NodePtr constructor = make_node(NodeKind::Constructor, c_line);
            constructor->params = parse_params();
            constructor->visibility = visibility;
            if (check("set_all") || check("zero_all")) {
                constructor->text = advance().text;
            }
            constructor->children.push_back(parse_block());
            class_->children.push_back(constructor);
            continue;
        }
        if (check("fn")) {
            NodePtr method = parse_function();
            method->flag = is_static;
            method->visibility = visibility;
            class_->children.push_back(method);
            continue;
        }
        if (check("constructor")) {
            int c_line = current().line;
            advance();
            NodePtr constructor = make_node(NodeKind::Constructor, c_line);
            constructor->params = parse_params();
            constructor->visibility = visibility;
            if (check("set_all") || check("zero_all")) {
                constructor->text = advance().text;
            }
            constructor->children.push_back(parse_block());
            class_->children.push_back(constructor);
            continue;
        }
        if (check("let") || check("var") || check("const") || check("constexpr")) {
            NodePtr field_source = parse_let_core(false, false);
            NodePtr field = make_node(NodeKind::Field, field_source->line);
            field->name = field_source->name;
            field->type = field_source->type;
            field->children = field_source->children;
            field->visibility = visibility;
            field->text = is_static ? "static" : "";
            class_->children.push_back(field);
            continue;
        }
        bool is_mutable = match("mutable");
        int field_line = current().line;
        TypeRef field_type = parse_type();
        while (true) {
            std::string field_name = expect_identifier("field name");
            NodePtr field = make_node(NodeKind::Field, field_line);
            field->type = field_type;
            field->name = field_name;
            field->visibility = visibility;
            field->flag = is_mutable;
            field->text = is_static ? "static" : "";
            if (match("=")) {
                field->children.push_back(parse_expression());
            }
            class_->children.push_back(field);
            if (!match(",")) {
                break;
            }
        }
        match(";");
    }
    return class_;
}

NodePtr Parser::parse_interface() {
    int line = current().line;
    advance();  // `interface` (or its alias `trait`)
    std::string name = expect_identifier("interface name");
    expect("{", "'{'");
    NodePtr interface_ = make_node(NodeKind::InterfaceDecl, line);
    interface_->name = name;
    while (!match("}")) {
        if (at_end()) {
            error("unterminated interface");
        }
        if (match(";") || match(",")) {
            continue;
        }
        if (!check("fn")) {
            error("an interface can only declare methods");
        }
        interface_->children.push_back(parse_function());
    }
    return interface_;
}

NodePtr Parser::parse_enum() {
    int line = current().line;
    expect("enum", "'enum'");
    std::string name = expect_identifier("enum name");
    if (match(":")) {
        parse_type();
    }
    expect("{", "'{'");
    NodePtr enum_ = make_node(NodeKind::EnumDecl, line);
    enum_->name = name;
    while (!match("}")) {
        if (at_end()) {
            error("unterminated enum");
        }
        if (match(",") || match(";")) {
            continue;
        }
        int member_line = current().line;
        std::string member_name = expect_identifier("enum member");
        NodePtr member = make_node(NodeKind::EnumMember, member_line);
        member->name = member_name;
        if (match("=")) {
            member->children.push_back(parse_expression());
        }
        enum_->children.push_back(member);
        match(",");
        match(";");
    }
    return enum_;
}

NodePtr Parser::parse_typedef() {
    int line = current().line;
    expect("typedef", "'typedef'");
    TypeRef type = parse_type();
    std::string name = expect_identifier("typedef name");
    match(";");
    NodePtr typedef_ = make_node(NodeKind::TypedefDecl, line);
    typedef_->name = name;
    typedef_->type = type;
    return typedef_;
}

NodePtr Parser::parse_let_core(bool top_level, bool consume_semicolon) {
    int line = current().line;
    std::string keyword = advance().text;
    bool is_const = keyword == "const" || keyword == "constexpr";
    if (looks_like_variable_declaration()) {
        TypeRef type = parse_type();
        std::string name = expect_identifier("variable name");
        NodePtr init = parse_declarator_init(type);
        if (consume_semicolon) {
            match(";");
        }
        NodePtr let = make_node(top_level ? NodeKind::GlobalVar : NodeKind::LetStmt, line);
        let->name = name;
        let->type = type;
        let->text = keyword;
        let->flag = is_const;
        if (init) {
            let->children.push_back(init);
        }
        return let;
    }
    std::string name = expect_identifier("variable name");
    if (!match(":")) {
        error("variable '" + name + "' needs a type annotation (use: i32 " + name + " = ...)");
    }
    TypeRef type = parse_type();
    NodePtr init;
    if (match("=")) {
        init = parse_expression();
    }
    if (consume_semicolon) {
        match(";");
    }
    NodePtr let = make_node(top_level ? NodeKind::GlobalVar : NodeKind::LetStmt, line);
    let->name = name;
    let->type = type;
    let->text = keyword;
    let->flag = is_const;
    if (init) {
        let->children.push_back(init);
    }
    return let;
}

NodePtr Parser::parse_block() {
    int line = current().line;
    expect("{", "'{'");
    NodePtr block = make_node(NodeKind::Block, line);
    while (!match("}")) {
        if (at_end()) {
            error("unterminated block");
        }
        block->body.push_back(parse_statement());
    }
    return block;
}

NodePtr Parser::parse_statement() {
    if (match(";")) {
        return make_node(NodeKind::Block, current().line);
    }
    if (check("static") || check("volatile")) {
        advance();
        return parse_statement();
    }
    if (check("using")) {
        return parse_using_directive();
    }
    if (check("{")) {
        return parse_block();
    }
    if (check("let") || check("var") || check("const") || check("constexpr")) {
        return parse_let_core(false);
    }
    if (check("if")) {
        return parse_if();
    }
    if (check("while")) {
        return parse_while();
    }
    if (check("do")) {
        return parse_do_while();
    }
    if (check("for")) {
        return parse_for();
    }
    if (check("foreach")) {
        return parse_foreach(true);
    }
    if (check("switch")) {
        return parse_switch();
    }
    if (check("match")) {
        return parse_match();
    }
    if (check("return")) {
        return parse_return();
    }
    if (check("break")) {
        int line = advance().line;
        match(";");
        return make_node(NodeKind::BreakStmt, line);
    }
    if (check("continue")) {
        int line = advance().line;
        match(";");
        return make_node(NodeKind::ContinueStmt, line);
    }
    if (check("fn") && peek(1).kind == TokenKind::Identifier && peek(2).text == "(") {
        return parse_function();
    }
    if (looks_like_variable_declaration()) {
        return parse_variable_declaration(false);
    }
    int line = current().line;
    NodePtr expr = parse_expression();
    match(";");
    NodePtr statement = make_node(NodeKind::ExprStmt, line);
    statement->children.push_back(expr);
    return statement;
}

NodePtr Parser::parse_condition() {
    if (match("(")) {
        NodePtr expr = parse_expression();
        expect(")", "')'");
        return expr;
    }
    return parse_expression();
}

NodePtr Parser::parse_body() {
    if (check("{")) {
        return parse_block();
    }
    int line = current().line;
    NodePtr statement = parse_statement();
    NodePtr block = make_node(NodeKind::Block, line);
    block->body.push_back(statement);
    return block;
}

NodePtr Parser::parse_if() {
    int line = current().line;
    expect("if", "'if'");
    NodePtr condition = parse_condition();
    NodePtr then = parse_body();
    NodePtr else_;
    if (match("else")) {
        if (check("if")) {
            else_ = parse_if();
        } else {
            else_ = parse_body();
        }
    }
    NodePtr if_ = make_node(NodeKind::IfStmt, line);
    if_->children.push_back(condition);
    if_->children.push_back(then);
    if_->children.push_back(else_);
    return if_;
}

NodePtr Parser::parse_while() {
    int line = current().line;
    expect("while", "'while'");
    NodePtr condition = parse_condition();
    NodePtr body = parse_body();
    NodePtr while_ = make_node(NodeKind::WhileStmt, line);
    while_->children.push_back(condition);
    while_->children.push_back(body);
    return while_;
}

NodePtr Parser::parse_do_while() {
    int line = current().line;
    expect("do", "'do'");
    NodePtr body = parse_body();
    expect("while", "'while'");
    NodePtr condition = parse_condition();
    match(";");
    NodePtr loop = make_node(NodeKind::DoWhileStmt, line);
    loop->children.push_back(body);
    loop->children.push_back(condition);
    return loop;
}

NodePtr Parser::parse_for() {
    int line = current().line;
    expect("for", "'for'");
    bool has_paren = match("(");
    size_t save = position;
    std::vector<std::string> vars;
    if (check_kind(TokenKind::Identifier)) {
        if (peek(1).text == "in" || peek(1).text == ":") {
            vars.push_back(advance().text);
        } else if (peek(1).text == "," && peek(2).kind == TokenKind::Identifier &&
                   (peek(3).text == "in" || peek(3).text == ":")) {
            vars.push_back(advance().text);
            expect(",", "','");
            vars.push_back(advance().text);
        }
    }
    if (!vars.empty() && (check("in") || check(":"))) {
        advance();
        NodePtr iterable = parse_expression();
        if (has_paren) {
            expect(")", "')'");
        }
        NodePtr body = parse_body();
        NodePtr loop = make_node(NodeKind::ForeachStmt, line);
        loop->names = vars;
        loop->children.push_back(iterable);
        loop->children.push_back(body);
        return loop;
    }
    position = save;

    NodePtr init;
    if (match(";")) {
        init = nullptr;
    } else {
        if (check("let") || check("var") || check("const") || check("constexpr")) {
            init = parse_let_core(false, false);
        } else if (looks_like_variable_declaration()) {
            init = parse_variable_declaration(false, false);
        } else {
            NodePtr expr = parse_expression();
            init = make_node(NodeKind::ExprStmt, line);
            init->children.push_back(expr);
        }
        expect(";", "';'");
    }
    NodePtr condition;
    if (!check(";")) {
        condition = parse_expression();
    }
    expect(";", "';'");
    NodePtr step;
    if (!check(")") && !check("{")) {
        step = parse_expression();
    }
    if (has_paren) {
        expect(")", "')'");
    }
    NodePtr body = parse_body();
    NodePtr loop = make_node(NodeKind::ForStmt, line);
    loop->children.push_back(init);
    loop->children.push_back(condition);
    loop->children.push_back(step);
    loop->children.push_back(body);
    return loop;
}

NodePtr Parser::parse_foreach(bool keyword) {
    int line = current().line;
    if (keyword) {
        expect("foreach", "'foreach'");
    } else {
        expect("for", "'for'");
    }
    bool has_paren = match("(");
    std::vector<std::string> vars;
    vars.push_back(expect_identifier("loop variable"));
    if (match(",")) {
        vars.push_back(expect_identifier("loop variable"));
    }
    if (!match("in") && !match(":")) {
        error("expected 'in' in foreach loop");
    }
    NodePtr iterable = parse_expression();
    if (has_paren) {
        expect(")", "')'");
    }
    NodePtr body = parse_body();
    NodePtr loop = make_node(NodeKind::ForeachStmt, line);
    loop->names = vars;
    loop->children.push_back(iterable);
    loop->children.push_back(body);
    return loop;
}

NodePtr Parser::parse_switch() {
    int line = current().line;
    expect("switch", "'switch'");
    NodePtr subject = parse_condition();
    expect("{", "'{'");
    NodePtr switch_ = make_node(NodeKind::SwitchStmt, line);
    switch_->children.push_back(subject);
    while (!match("}")) {
        if (at_end()) {
            error("unterminated switch");
        }
        if (match(";")) {
            continue;
        }
        NodePtr case_ = make_node(NodeKind::CaseClause, current().line);
        if (match("case")) {
            colon_member_suppression++;
            case_->children.push_back(parse_expression());
            colon_member_suppression--;
            expect(":", "':'");
        } else if (match("default")) {
            expect(":", "':'");
            case_->children.push_back(nullptr);
        } else {
            error("expected 'case' or 'default'");
        }
        while (!check("case") && !check("default") && !check("}")) {
            case_->body.push_back(parse_statement());
        }
        switch_->body.push_back(case_);
    }
    return switch_;
}

NodePtr Parser::parse_match(bool as_expression) {
    int line = current().line;
    expect("match", "'match'");
    NodePtr subject = parse_condition();
    expect("{", "'{'");
    NodePtr match_node = make_node(as_expression ? NodeKind::MatchExpr : NodeKind::MatchStmt, line);
    match_node->children.push_back(subject);
    while (!match("}")) {
        if (at_end()) {
            error("unterminated match");
        }
        if (match(";") || match(",")) {
            continue;
        }
        NodePtr arm = make_node(NodeKind::MatchArm, current().line);
        arm->children.push_back(parse_expression());
        expect("=>", "'=>'");
        if (as_expression) {
            if (check("{")) {
                arm->children.push_back(parse_block());
            } else {
                arm->children.push_back(parse_expression());
            }
        } else if (check("{")) {
            arm->children.push_back(parse_block());
        } else {
            arm->children.push_back(parse_expression());
        }
        match(";");
        match(",");
        match_node->body.push_back(arm);
    }
    return match_node;
}

NodePtr Parser::parse_return() {
    int line = current().line;
    expect("return", "'return'");
    NodePtr return_ = make_node(NodeKind::ReturnStmt, line);
    if (!check(";") && !check("}") && !at_end()) {
        return_->children.push_back(parse_expression());
    }
    match(";");
    return return_;
}

Param Parser::parse_param() {
    Param result;
    if (match("...")) {
        result.is_variadic = true;
        result.type.name = "any";
        return result;
    }
    result.type = parse_type();
    if (match("...")) {
        result.is_variadic = true;
    }
    if (check(",") || check(")")) {
        return result;
    }
    result.name = expect_identifier("parameter name");
    if (!result.is_variadic && match("=")) {
        result.default_ = parse_expression();
    }
    return result;
}

std::vector<Param> Parser::parse_params() {
    std::vector<Param> params;
    expect("(", "'('");
    while (!check(")")) {
        params.push_back(parse_param());
        if (params.back().is_variadic) {
            break;
        }
        if (!match(",")) {
            break;
        }
    }
    expect(")", "')'");
    return params;
}

TypeRef Parser::parse_type() {
    while (check("volatile") || check("const")) {
        advance();
    }
    if (check("fn") && peek(1).text == "(") {
        // a function type: fn(i64, f64) -> bool
        advance();
        expect("(", "'('");
        TypeRef function;
        function.is_function = true;
        if (!check(")")) {
            do {
                function.parameters.push_back(parse_type());
            } while (match(","));
        }
        expect(")", "')'");
        if (match("->")) {
            function.result_type = std::make_shared<TypeRef>(parse_type());
        }
        return function;
    }
    if (!check_kind(TokenKind::Identifier)) {
        error("expected type name");
    }
    TypeRef result;
    result.name = advance().text;
    if (match("<")) {
        do {
            result.arguments.push_back(parse_type());
        } while (match(","));
        expect_generic_close();
    }
    while (true) {
        if (match("*")) {
            result.pointer_depth++;
            continue;
        }
        if (match("**")) {
            result.pointer_depth += 2;
            continue;
        }
        if (check("[") && peek(1).text == "]") {
            advance();
            advance();
            result.is_array = true;
            continue;
        }
        if (match("&")) {
            // `T&` is a reference; on an array type it marks the elements
            // (`T&[]` is an array of references) - the printer writes & then []
            result.is_reference = true;
            continue;
        }
        break;
    }
    return result;
}

bool Parser::looks_like_variable_declaration() {
    if (!check_kind(TokenKind::Identifier)) {
        return false;
    }
    if (reserved_words().count(current().text)) {
        return false;
    }
    size_t save = position;
    bool result = false;
    try {
        parse_type();
        result = check_kind(TokenKind::Identifier);
    } catch (const CompileError&) {
        result = false;
    }
    position = save;
    return result;
}

NodePtr Parser::parse_variable_declaration(bool top_level, bool consume_semicolon) {
    int line = current().line;
    TypeRef type = parse_type();
    NodePtr block = make_node(NodeKind::Block, line);
    block->text = "declarators";
    while (true) {
        std::string name = expect_identifier("variable name");
        NodePtr init = parse_declarator_init(type);
        NodePtr variable = make_node(top_level ? NodeKind::GlobalVar : NodeKind::LetStmt, line);
        variable->name = name;
        variable->type = type;
        variable->text = "var";
        if (init) {
            variable->children.push_back(init);
        }
        block->body.push_back(variable);
        if (!match(",")) {
            break;
        }
    }
    if (consume_semicolon) {
        match(";");
    }
    if (block->body.size() == 1) {
        return block->body[0];
    }
    return block;
}

NodePtr Parser::parse_declarator_init(const TypeRef& type) {
    if (match("=")) {
        if (check("{")) {
            return parse_brace_init(type);
        }
        return parse_expression();
    }
    if (check("(")) {
        return parse_paren_init(type);
    }
    if (check("{")) {
        return parse_brace_init(type);
    }
    return make_default_init(type);
}

NodePtr Parser::parse_paren_init(const TypeRef& type) {
    int line = current().line;
    expect("(", "'('");
    std::vector<NodePtr> args;
    while (!check(")")) {
        args.push_back(parse_expression());
        if (!match(",")) {
            break;
        }
    }
    expect(")", "')'");
    if (IsPrimitiveTypeName(type.name)) {
        if (args.empty()) {
            return make_node(NodeKind::NullLit, line);
        }
        NodePtr cast = make_node(NodeKind::Cast, line);
        cast->type = type;
        cast->text = "c_cast";
        cast->children.push_back(args[0]);
        return cast;
    }
    NodePtr callee = make_node(NodeKind::Ident, line);
    callee->name = type.name;
    NodePtr call = make_node(NodeKind::Call, line);
    call->children.push_back(callee);
    for (const NodePtr& arg : args) {
        call->children.push_back(arg);
    }
    return call;
}

NodePtr Parser::parse_brace_init(const TypeRef& type) {
    int line = current().line;
    expect("{", "'{'");
    bool designated = check(".");
    bool named = !designated && !check("}") &&
                 (check_kind(TokenKind::Identifier) || check_kind(TokenKind::String)) &&
                 peek(1).text == ":";
    if (designated || named) {
        NodePtr object = make_node(NodeKind::ObjectLit, line);
        object->type = type;
        while (!match("}")) {
            std::string field;
            if (designated) {
                expect(".", "'.'");
                field = expect_identifier("field name");
                expect("=", "'='");
            } else {
                field = advance().text;
                expect(":", "':'");
            }
            object->names.push_back(field);
            object->children.push_back(parse_expression());
            match(",");
        }
        return object;
    }
    std::vector<NodePtr> args;
    while (!check("}")) {
        args.push_back(parse_expression());
        if (!match(",")) {
            break;
        }
    }
    expect("}", "'}'");
    if (IsPrimitiveTypeName(type.name)) {
        if (args.empty()) {
            return make_node(NodeKind::NullLit, line);
        }
        NodePtr cast = make_node(NodeKind::Cast, line);
        cast->type = type;
        cast->text = "c_cast";
        cast->children.push_back(args[0]);
        return cast;
    }
    NodePtr callee = make_node(NodeKind::Ident, line);
    callee->name = type.name;
    NodePtr call = make_node(NodeKind::Call, line);
    call->children.push_back(callee);
    for (const NodePtr& arg : args) {
        call->children.push_back(arg);
    }
    return call;
}

NodePtr Parser::make_default_init(const TypeRef& type) {
    int line = current().line;
    if (type.name == "bool") {
        NodePtr literal = make_node(NodeKind::BoolLit, line);
        literal->flag = false;
        return literal;
    }
    if (type.name == "string" || type.name == "char") {
        NodePtr literal = make_node(NodeKind::StringLit, line);
        literal->text = "";
        return literal;
    }
    if (class_types.count(type.name) && type.pointer_depth == 0 && !type.is_array) {
        NodePtr callee = make_node(NodeKind::Ident, line);
        callee->name = type.name;
        NodePtr call = make_node(NodeKind::Call, line);
        call->children.push_back(callee);
        return call;
    }
    if (IsPrimitiveTypeName(type.name) && type.name != "any" && type.name != "auto" &&
        type.name != "void" && type.pointer_depth == 0 && !type.is_array) {
        NodePtr literal = make_node(NodeKind::IntLit, line);
        literal->int_value = 0;
        return literal;
    }
    return make_node(NodeKind::NullLit, line);
}

NodePtr Parser::parse_expression() {
    return parse_assignment();
}

NodePtr Parser::parse_assignment() {
    NodePtr left = parse_ternary();
    static const std::set<std::string> assign_ops = {
        "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="
    };
    if (current().kind == TokenKind::Symbol && assign_ops.count(current().text)) {
        std::string op = advance().text;
        NodePtr right = parse_assignment();
        NodePtr assign = make_node(NodeKind::Assign, left->line);
        assign->text = op;
        assign->children.push_back(left);
        assign->children.push_back(right);
        return assign;
    }
    return left;
}

NodePtr Parser::parse_ternary() {
    NodePtr condition = parse_logical_or();
    if (match("?")) {
        colon_member_suppression++;
        NodePtr then = parse_expression();
        colon_member_suppression--;
        expect(":", "':'");
        NodePtr else_ = parse_expression();
        NodePtr ternary = make_node(NodeKind::Ternary, condition->line);
        ternary->children.push_back(condition);
        ternary->children.push_back(then);
        ternary->children.push_back(else_);
        return ternary;
    }
    return condition;
}

NodePtr Parser::parse_logical_or() {
    NodePtr left = parse_logical_and();
    while (match("||")) {
        NodePtr right = parse_logical_and();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = "||";
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_logical_and() {
    NodePtr left = parse_bitwise_or();
    while (match("&&")) {
        NodePtr right = parse_bitwise_or();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = "&&";
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_bitwise_or() {
    NodePtr left = parse_bitwise_xor();
    while (match("|")) {
        NodePtr right = parse_bitwise_xor();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = "|";
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_bitwise_xor() {
    NodePtr left = parse_bitwise_and();
    while (match("^")) {
        NodePtr right = parse_bitwise_and();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = "^";
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_bitwise_and() {
    NodePtr left = parse_equality();
    while (match("&")) {
        NodePtr right = parse_equality();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = "&";
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_equality() {
    NodePtr left = parse_comparison();
    while (check("==") || check("!=")) {
        std::string op = advance().text;
        NodePtr right = parse_comparison();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = op;
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_comparison() {
    NodePtr left = parse_range();
    while (check("<") || check(">") || check("<=") || check(">=")) {
        std::string op = advance().text;
        NodePtr right = parse_range();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = op;
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_range() {
    NodePtr left = parse_shift();
    if (match("..")) {
        NodePtr right = parse_shift();
        NodePtr range = make_node(NodeKind::Range, left->line);
        range->children.push_back(left);
        range->children.push_back(right);
        return range;
    }
    return left;
}

NodePtr Parser::parse_shift() {
    NodePtr left = parse_additive();
    while (check("<<") || check(">>")) {
        std::string op = advance().text;
        NodePtr right = parse_additive();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = op;
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_additive() {
    NodePtr left = parse_multiplicative();
    while (check("+") || check("-")) {
        std::string op = advance().text;
        NodePtr right = parse_multiplicative();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = op;
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_multiplicative() {
    NodePtr left = parse_cast();
    while (check("*") || check("/") || check("%")) {
        std::string op = advance().text;
        NodePtr right = parse_cast();
        NodePtr binary = make_node(NodeKind::Binary, left->line);
        binary->text = op;
        binary->children.push_back(left);
        binary->children.push_back(right);
        left = binary;
    }
    return left;
}

NodePtr Parser::parse_unary() {
    if (check("static_cast") || check("dynamic_cast") || check("bit_cast") || check("reinterpret_cast")) {
        Token cast_token = advance();
        expect("<", "'<'");
        TypeRef type = parse_type();
        expect_generic_close();
        expect("(", "'('");
        NodePtr operand = parse_expression();
        expect(")", "')'");
        NodePtr cast = make_node(NodeKind::Cast, cast_token.line);
        cast->text = cast_token.text;
        cast->type = type;
        cast->children.push_back(operand);
        return cast;
    }
    if (check("!") || check("-") || check("+") || check("~") || check("&") || check("*")) {
        Token op = advance();
        NodePtr operand = parse_unary();
        NodePtr unary = make_node(NodeKind::Unary, op.line);
        unary->text = op.text;
        unary->children.push_back(operand);
        return unary;
    }
    if (check("**")) {
        // in prefix position it is a double dereference, not power
        Token op = advance();
        NodePtr operand = parse_unary();
        NodePtr inner = make_node(NodeKind::Unary, op.line);
        inner->text = "*";
        inner->children.push_back(operand);
        NodePtr outer = make_node(NodeKind::Unary, op.line);
        outer->text = "*";
        outer->children.push_back(inner);
        return outer;
    }
    if (check("++") || check("--")) {
        Token op = advance();
        NodePtr operand = parse_unary();
        NodePtr inc_dec = make_node(NodeKind::IncDec, op.line);
        inc_dec->text = op.text;
        inc_dec->flag = true;
        inc_dec->children.push_back(operand);
        return inc_dec;
    }
    NodePtr expr = parse_postfix();
    if (match("**")) {
        NodePtr right = parse_unary();
        NodePtr binary = make_node(NodeKind::Binary, expr->line);
        binary->text = "**";
        binary->children.push_back(expr);
        binary->children.push_back(right);
        return binary;
    }
    return expr;
}

NodePtr Parser::parse_cast() {
    if (check("(") && cast_ahead()) {
        Token open = advance();
        TypeRef type = parse_type();
        expect(")", "')'");
        NodePtr operand = parse_cast();
        NodePtr cast = make_node(NodeKind::Cast, open.line);
        cast->text = "c_cast";
        cast->type = type;
        cast->children.push_back(operand);
        return cast;
    }
    NodePtr expr = parse_unary();
    while (match("as")) {
        NodePtr cast = make_node(NodeKind::Cast, expr->line);
        cast->text = "as";
        cast->type = parse_type();
        cast->children.push_back(expr);
        expr = cast;
    }
    return expr;
}

NodePtr Parser::parse_postfix() {
    NodePtr expr = parse_primary();
    while (true) {
        if (match("(")) {
            NodePtr call = make_node(NodeKind::Call, expr->line);
            call->children.push_back(expr);
            while (!check(")")) {
                call->children.push_back(parse_expression());
                if (!match(",")) {
                    break;
                }
            }
            expect(")", "')'");
            expr = call;
            continue;
        }
        if (match("[")) {
            NodePtr index = make_node(NodeKind::Index, expr->line);
            index->children.push_back(expr);
            index->children.push_back(parse_expression());
            expect("]", "']'");
            expr = index;
            continue;
        }
        if (match(".") || match("->") || match("::")) {
            NodePtr member = make_node(NodeKind::Member, expr->line);
            member->children.push_back(expr);
            member->name = expect_identifier("member name");
            expr = member;
            continue;
        }
        if (colon_member_suppression == 0 && check(":") && peek(1).kind == TokenKind::Identifier) {
            advance();
            NodePtr member = make_node(NodeKind::Member, expr->line);
            member->children.push_back(expr);
            member->name = expect_identifier("member name");
            expr = member;
            continue;
        }
        if (match("++") || match("--")) {
            NodePtr inc_dec = make_node(NodeKind::IncDec, expr->line);
            inc_dec->text = tokens[position - 1].text;
            inc_dec->flag = false;
            inc_dec->children.push_back(expr);
            expr = inc_dec;
            continue;
        }
        break;
    }
    return expr;
}

bool Parser::object_literal_ahead() const {
    size_t probe = position + 1;
    if (probe >= tokens.size() || tokens[probe].text != "{") {
        return false;
    }
    probe++;
    if (probe < tokens.size() && tokens[probe].text == "}") {
        return true;
    }
    if (probe < tokens.size() && tokens[probe].text == ".") {
        return true;
    }
    if (probe + 1 < tokens.size() &&
        (tokens[probe].kind == TokenKind::Identifier || tokens[probe].kind == TokenKind::String) &&
        tokens[probe + 1].text == ":") {
        return true;
    }
    return false;
}

NodePtr Parser::parse_primary() {
    Token tok = current();
    if (tok.kind == TokenKind::Int) {
        advance();
        NodePtr literal = make_node(NodeKind::IntLit, tok.line);
        literal->int_value = tok.int_value;
        return literal;
    }
    if (tok.kind == TokenKind::Float) {
        advance();
        NodePtr literal = make_node(NodeKind::FloatLit, tok.line);
        literal->float_value = tok.float_value;
        return literal;
    }
    if (tok.kind == TokenKind::String) {
        advance();
        NodePtr literal = make_node(NodeKind::StringLit, tok.line);
        literal->text = tok.text;
        return literal;
    }
    if (tok.kind == TokenKind::Identifier) {
        if (tok.text == "match" && !object_literal_ahead()) {
            return parse_match(true);
        }
        if (tok.text == "sizeof") {
            advance();
            expect("(", "'('");
            TypeRef type = parse_type();
            expect(")", "')'");
            NodePtr literal = make_node(NodeKind::IntLit, tok.line);
            literal->int_value = type_size(type);
            return literal;
        }
        if (tok.text == "true" || tok.text == "false") {
            advance();
            NodePtr literal = make_node(NodeKind::BoolLit, tok.line);
            literal->flag = tok.text == "true";
            return literal;
        }
        if (tok.text == "null" || tok.text == "nullptr" || tok.text == "nullref") {
            advance();
            return make_node(NodeKind::NullLit, tok.line);
        }
        if (tok.text == "new") {
            advance();
            TypeRef type = parse_type();
            std::vector<NodePtr> args;
            if (match("(")) {
                while (!check(")")) {
                    args.push_back(parse_expression());
                    if (!match(",")) {
                        break;
                    }
                }
                expect(")", "')'");
            } else if (match("{")) {
                while (!check("}")) {
                    args.push_back(parse_expression());
                    if (!match(",")) {
                        break;
                    }
                }
                expect("}", "'}'");
            }
            NodePtr callee = make_node(NodeKind::Ident, tok.line);
            callee->name = type.name;
            NodePtr call = make_node(NodeKind::Call, tok.line);
            call->children.push_back(callee);
            for (const NodePtr& arg : args) {
                call->children.push_back(arg);
            }
            return call;
        }
        if ((tok.text == "fn" || tok.text == "lambda") && peek(1).text == "(") {
            advance();
            NodePtr lambda = make_node(NodeKind::Lambda, tok.line);
            lambda->params = parse_params();
            if (match("->")) {
                lambda->type = parse_type();
            } else {
                error("lambda needs a return type (-> i64, -> string, ...)");
            }
            if (check("{")) {
                lambda->children.push_back(parse_block());
            } else {
                expect("=>", "'=>'");
                if (check("{")) {
                    lambda->children.push_back(parse_block());
                } else {
                    lambda->children.push_back(parse_expression());
                }
            }
            return lambda;
        }
        if (object_literal_ahead()) {
            return parse_object_literal();
        }
        advance();
        NodePtr ident = make_node(NodeKind::Ident, tok.line);
        ident->name = tok.text;
        return ident;
    }
    if (match("(")) {
        NodePtr expr = parse_expression();
        expect(")", "')'");
        return expr;
    }
    if (check("[")) {
        return parse_array_literal();
    }
    error("unexpected token '" + tok.text + "'");
}

NodePtr Parser::parse_array_literal() {
    Token open = expect("[", "'['");
    NodePtr array = make_node(NodeKind::ArrayLit, open.line);
    while (!check("]")) {
        array->children.push_back(parse_expression());
        if (!match(",")) {
            break;
        }
    }
    expect("]", "']'");
    return array;
}

NodePtr Parser::parse_object_literal() {
    Token type_token = advance();
    expect("{", "'{'");
    NodePtr object = make_node(NodeKind::ObjectLit, type_token.line);
    object->type.name = type_token.text;
    while (!match("}")) {
        std::string field_name;
        if (match(".")) {
            field_name = expect_identifier("field name");
            expect("=", "'='");
        } else if (check_kind(TokenKind::Identifier) || check_kind(TokenKind::String)) {
            field_name = advance().text;
            expect(":", "':'");
        } else {
            error("expected field name");
        }
        object->names.push_back(field_name);
        object->children.push_back(parse_expression());
        match(",");
    }
    return object;
}

void Parser::expect_generic_close() {
    if (check(">>")) {
        Token first = current();
        Token second = first;
        first.text = ">";
        second.text = ">";
        tokens[position] = first;
        tokens.insert(tokens.begin() + static_cast<long>(position) + 1, second);
        advance();
        return;
    }
    expect(">", "'>'");
}

void Parser::collect_known_types() {
    static const char* primitives[] = {
        "i1", "i2", "i4", "i8", "i16", "i32", "i64", "i128",
        "u1", "u2", "u4", "u8", "u16", "u32", "u64", "u128",
        "f16", "f32", "f64", "bool", "char", "string", "void", "any", "auto"
    };
    for (const char* name : primitives) {
        known_types.insert(name);
    }
    for (size_t index = 0; index + 1 < tokens.size(); index++) {
        if (tokens[index].kind == TokenKind::Identifier &&
            (tokens[index].text == "struct" || tokens[index].text == "class" ||
             tokens[index].text == "interface" || tokens[index].text == "trait" ||
             tokens[index].text == "enum") &&
            tokens[index + 1].kind == TokenKind::Identifier) {
            known_types.insert(tokens[index + 1].text);
            if (tokens[index].text != "enum") {
                class_types.insert(tokens[index + 1].text);
            }
        }
        if (tokens[index].text == "typedef") {
            size_t end = index + 1;
            while (end < tokens.size() && tokens[end].text != ";") {
                end++;
            }
            for (size_t probe = end; probe > index; probe--) {
                if (tokens[probe - 1].kind == TokenKind::Identifier) {
                    known_types.insert(tokens[probe - 1].text);
                    break;
                }
            }
        }
        if (tokens[index].text == "<") {
            int depth = 1;
            size_t probe = index + 1;
            while (probe < tokens.size() && depth > 0) {
                if (tokens[probe].text == "<") {
                    depth++;
                } else if (tokens[probe].text == ">") {
                    depth--;
                } else if (tokens[probe].text == ">>") {
                    depth -= 2;
                } else if (depth == 1 && tokens[probe].kind == TokenKind::Identifier &&
                           probe + 1 < tokens.size() &&
                           (tokens[probe + 1].text == "," || tokens[probe + 1].text == ">" ||
                            tokens[probe + 1].text == ">>" || tokens[probe + 1].text == ":")) {
                    known_types.insert(tokens[probe].text);
                }
                probe++;
            }
        }
    }
}

bool Parser::cast_ahead() {
    if (!check("(")) {
        return false;
    }
    size_t save = position;
    advance();
    if (!check_kind(TokenKind::Identifier)) {
        position = save;
        return false;
    }
    std::string type_name = current().text;
    bool result = false;
    try {
        parse_type();
        if (check(")")) {
            advance();
            if (starts_expression(current()) && known_types.count(type_name)) {
                result = true;
            }
        }
    } catch (const CompileError&) {
        result = false;
    }
    position = save;
    return result;
}

bool Parser::starts_expression(const Token& token) {
    if (token.kind == TokenKind::Int || token.kind == TokenKind::Float ||
        token.kind == TokenKind::String || token.kind == TokenKind::Identifier) {
        return true;
    }
    if (token.kind == TokenKind::Symbol) {
        static const std::set<std::string> starters = {
            "(", "[", "-", "+", "!", "~", "&", "*", "++", "--"
        };
        return starters.count(token.text) > 0;
    }
    return false;
}

NodePtr parse_source(const std::string& source, const std::string& source_path) {
    std::string expanded = preprocess(source);
    Parser source_parser(tokenize(expanded), source_path);
    return source_parser.parse_program();
}

}

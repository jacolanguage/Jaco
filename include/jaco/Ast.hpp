#pragma once

#include <memory>
#include <string>
#include <vector>

#include "jaco/Common.hpp"

namespace Jaco {

enum class NodeKind {
    Program, Import, Namespace, FnDecl, StructDecl, ClassDecl, InterfaceDecl, EnumDecl, TypedefDecl, GlobalVar,
    Field, EnumMember, Constructor,
    Block, LetStmt, ExprStmt, IfStmt, WhileStmt, DoWhileStmt, ForStmt, ForeachStmt,
    SwitchStmt, CaseClause, MatchStmt, MatchExpr, MatchArm, ReturnStmt, BreakStmt, ContinueStmt,
    UsingDirective,
    IntLit, FloatLit, StringLit, BoolLit, NullLit, Ident,
    ArrayLit, ObjectLit, Call, Member, Index, Unary, Binary, Assign, Ternary, Lambda, Cast, Range, IncDec
};

struct Node;
using NodePtr = std::shared_ptr<Node>;

struct Param {
    TypeRef type;
    std::string name;
    NodePtr default_;
    bool is_variadic = false;
};

struct Node {
    NodeKind kind;
    int line = 1;
    std::string name;
    std::string text;
    std::string source_file;
    TypeRef type;
    __int128 int_value = 0;
    double float_value = 0;
    bool flag = false;
    std::string visibility;
    std::string import_library;
    std::vector<NodePtr> children;
    std::vector<NodePtr> body;
    std::vector<std::string> names;
    std::vector<TypeRef> types;
    std::vector<Param> params;

    explicit Node(NodeKind kind_value, int line_value = 1)
        : kind(kind_value), line(line_value) {}
};

inline NodePtr make_node(NodeKind kind, int line = 1) {
    return std::make_shared<Node>(kind, line);
}

}

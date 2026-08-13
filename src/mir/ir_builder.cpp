#include "ir.h"

#include <algorithm>
#include <utility>

namespace mc {

namespace {
std::string attr(const AstNode& node, const std::string& name) {
    for (const auto& item : node.attributes) {
        if (item.first == name) {
            return item.second;
        }
    }
    return "";
}

const AstNode* firstChildKind(const AstNode& node, const std::string& kind) {
    for (const auto& child : node.children) {
        if (child->kind == kind) {
            return child.get();
        }
    }
    return nullptr;
}
MirExprPtr buildExpr(const AstNode& expr, const SemanticResult& semantic);

std::unique_ptr<MirAddress> buildAddress(const AstNode& lval, const SemanticResult& semantic) {
    auto address = std::make_unique<MirAddress>();
    address->loc = lval.range.begin;
    address->name = attr(lval, "name");
    address->type = semantic.typeOf(lval);
    for (const auto& index : lval.children) {
        if (index->kind == "Index") {
            address->indices.push_back(buildExpr(*index->children.front(), semantic));
        }
    }
    return address;
}

MirExprPtr makeExpr(MirExprKind kind, SourceLocation loc, Type type) {
    auto expr = std::make_unique<MirExpr>();
    expr->kind = kind;
    expr->loc = loc;
    expr->type = std::move(type);
    return expr;
}

MirStmtPtr makeStmt(MirStmtKind kind, SourceLocation loc) {
    auto stmt = std::make_unique<MirStmt>();
    stmt->kind = kind;
    stmt->loc = loc;
    return stmt;
}

MirExprPtr buildExpr(const AstNode& expr, const SemanticResult& semantic) {
    if (expr.kind == "ConstExp" || expr.kind == "Cond" || expr.kind == "ParenExpr") {
        return buildExpr(*expr.children.front(), semantic);
    }

    Type type = semantic.typeOf(expr);
    if (expr.kind == "IntLiteral" || expr.kind == "FloatLiteral") {
        MirExprPtr node = makeExpr(MirExprKind::Const, expr.range.begin, type);
        node->value = attr(expr, "value");
        return node;
    }
    if (expr.kind == "StringLiteral") {
        MirExprPtr node = makeExpr(MirExprKind::String, expr.range.begin, type);
        node->value = attr(expr, "value");
        return node;
    }
    if (expr.kind == "LVal") {
        if (type.isArray()) {
            MirExprPtr node = makeExpr(MirExprKind::Address, expr.range.begin, type);
            node->address = buildAddress(expr, semantic);
            return node;
        }
        MirExprPtr node = makeExpr(MirExprKind::Load, expr.range.begin, type);
        node->address = buildAddress(expr, semantic);
        return node;
    }
    if (expr.kind == "UnaryExpr") {
        MirExprPtr node = makeExpr(MirExprKind::Unary, expr.range.begin, type);
        node->op = attr(expr, "op");
        node->operands.push_back(buildExpr(*expr.children.front(), semantic));
        return node;
    }
    if (expr.kind == "BinaryExpr") {
        std::vector<const AstNode*> leftSpine;
        const AstNode* cursor = &expr;
        while (cursor->kind == "BinaryExpr") {
            leftSpine.push_back(cursor);
            cursor = cursor->children.at(0).get();
        }
        MirExprPtr accumulated = buildExpr(*cursor, semantic);
        for (auto it = leftSpine.rbegin(); it != leftSpine.rend(); ++it) {
            const AstNode& binary = **it;
            MirExprPtr node =
                makeExpr(MirExprKind::Binary, binary.range.begin, semantic.typeOf(binary));
            node->op = attr(binary, "op");
            node->operands.push_back(std::move(accumulated));
            node->operands.push_back(buildExpr(*binary.children.at(1), semantic));
            accumulated = std::move(node);
        }
        return accumulated;
    }
    if (expr.kind == "CallExpr") {
        MirExprPtr node = makeExpr(MirExprKind::Call, expr.range.begin, type);
        node->callee = attr(expr, "callee");
        const AstNode* args = firstChildKind(expr, "Args");
        if (args != nullptr) {
            for (const auto& arg : args->children) {
                node->operands.push_back(buildExpr(*arg, semantic));
            }
        }
        return node;
    }
    if (expr.kind == "VectorConstructExpr") {
        MirExprPtr node = makeExpr(MirExprKind::VectorConstruct, expr.range.begin, type);
        for (const auto& lane : expr.children) node->operands.push_back(buildExpr(*lane, semantic));
        return node;
    }
    if (expr.kind == "VectorSplatExpr") {
        MirExprPtr node = makeExpr(MirExprKind::VectorSplat, expr.range.begin, type);
        node->operands.push_back(buildExpr(*expr.children.at(0), semantic));
        return node;
    }
    if (expr.kind == "VectorExtractExpr") {
        MirExprPtr node = makeExpr(MirExprKind::VectorExtract, expr.range.begin, type);
        node->operands.push_back(buildExpr(*expr.children.at(0), semantic));
        node->value = std::to_string(semantic.vectorLaneOf(expr));
        return node;
    }
    if (expr.kind == "VectorInsertExpr") {
        MirExprPtr node = makeExpr(MirExprKind::VectorInsert, expr.range.begin, type);
        node->operands.push_back(buildExpr(*expr.children.at(0), semantic));
        node->operands.push_back(buildExpr(*expr.children.at(2), semantic));
        node->value = std::to_string(semantic.vectorLaneOf(expr));
        return node;
    }

    MirExprPtr node = makeExpr(MirExprKind::Const, expr.range.begin, Type::invalid());
    node->value = "0";
    node->metadata["unknown_ast_kind"] = expr.kind;
    return node;
}

MirInitPtr buildInit(const AstNode& init, const SemanticResult& semantic) {
    auto node = std::make_unique<MirInit>();
    node->loc = init.range.begin;
    if (init.kind == "InitExpr" || init.kind == "ConstInitExpr") {
        node->kind = MirInitKind::Expr;
        node->expr = buildExpr(*init.children.front(), semantic);
        return node;
    }

    node->kind = MirInitKind::List;
    for (const auto& child : init.children) {
        node->children.push_back(buildInit(*child, semantic));
    }
    return node;
}

MirDecl buildDecl(const AstNode& def, bool isConst, const SemanticResult& semantic) {
    MirDecl decl;
    decl.loc = def.range.begin;
    decl.name = attr(def, "name");
    decl.type = semantic.typeOf(def);
    decl.isConst = isConst;
    for (const auto& child : def.children) {
        if (child->kind == "InitExpr" || child->kind == "InitList" || child->kind == "ConstInitExpr" ||
            child->kind == "ConstInitList") {
            decl.init = buildInit(*child, semantic);
        }
    }
    return decl;
}

void buildGlobalDecls(std::vector<MirDecl>& out, const AstNode& decl, const SemanticResult& semantic) {
    bool isConst = decl.kind == "ConstDecl";
    for (const auto& def : decl.children) {
        if (def->kind == "ConstDef" || def->kind == "VarDef") {
            out.push_back(buildDecl(*def, isConst, semantic));
        }
    }
}

MirStmtPtr buildStmt(const AstNode& stmt, const SemanticResult& semantic);

void appendLocalDecls(MirStmt& block, const AstNode& decl, const SemanticResult& semantic) {
    bool isConst = decl.kind == "ConstDecl";
    for (const auto& def : decl.children) {
        if (def->kind != "ConstDef" && def->kind != "VarDef") {
            continue;
        }
        MirStmtPtr local = makeStmt(MirStmtKind::Local, def->range.begin);
        local->local = buildDecl(*def, isConst, semantic);
        block.statements.push_back(std::move(local));
    }
}

MirStmtPtr buildBlock(const AstNode& blockAst, const SemanticResult& semantic) {
    MirStmtPtr block = makeStmt(MirStmtKind::Block, blockAst.range.begin);
    for (const auto& child : blockAst.children) {
        if (child->kind == "ConstDecl" || child->kind == "VarDecl") {
            appendLocalDecls(*block, *child, semantic);
        } else {
            block->statements.push_back(buildStmt(*child, semantic));
        }
    }
    return block;
}

MirStmtPtr buildStmt(const AstNode& stmt, const SemanticResult& semantic) {
    if (stmt.kind == "Block") {
        return buildBlock(stmt, semantic);
    }
    if (stmt.kind == "EmptyStmt") {
        return makeStmt(MirStmtKind::Nop, stmt.range.begin);
    }
    if (stmt.kind == "ExprStmt") {
        MirStmtPtr node = makeStmt(MirStmtKind::Eval, stmt.range.begin);
        if (!stmt.children.empty()) {
            node->expr = buildExpr(*stmt.children.front(), semantic);
        }
        return node;
    }
    if (stmt.kind == "AssignStmt") {
        MirStmtPtr node = makeStmt(MirStmtKind::Store, stmt.range.begin);
        node->address = buildAddress(*stmt.children.at(0), semantic);
        node->expr = buildExpr(*stmt.children.at(1), semantic);
        return node;
    }
    if (stmt.kind == "IfStmt") {
        MirStmtPtr node = makeStmt(MirStmtKind::If, stmt.range.begin);
        node->condition = buildExpr(*stmt.children.at(0), semantic);
        node->thenStmt = buildStmt(*stmt.children.at(1), semantic);
        if (stmt.children.size() > 2 && stmt.children.at(2)->kind == "Else") {
            node->elseStmt = buildStmt(*stmt.children.at(2)->children.front(), semantic);
        }
        return node;
    }
    if (stmt.kind == "WhileStmt") {
        MirStmtPtr node = makeStmt(MirStmtKind::While, stmt.range.begin);
        node->condition = buildExpr(*stmt.children.at(0), semantic);
        node->body = buildStmt(*stmt.children.at(1), semantic);
        node->metadata["parallel_candidate"] = "unknown";
        return node;
    }
    if (stmt.kind == "BreakStmt") {
        return makeStmt(MirStmtKind::Break, stmt.range.begin);
    }
    if (stmt.kind == "ContinueStmt") {
        return makeStmt(MirStmtKind::Continue, stmt.range.begin);
    }
    if (stmt.kind == "ReturnStmt") {
        MirStmtPtr node = makeStmt(MirStmtKind::Return, stmt.range.begin);
        if (!stmt.children.empty()) {
            node->expr = buildExpr(*stmt.children.front(), semantic);
        }
        return node;
    }
    MirStmtPtr node = makeStmt(MirStmtKind::Nop, stmt.range.begin);
    node->metadata["unknown_ast_kind"] = stmt.kind;
    return node;
}

MirFunction buildFunction(const AstNode& fn, const SemanticResult& semantic) {
    const FunctionInfo& info = semantic.functions.at(attr(fn, "name"));
    MirFunction result;
    result.loc = fn.range.begin;
    result.name = info.name;
    result.returnType = info.returnType;
    result.params = info.params;
    // Semantic analysis has already established the language's unique program entry.
    result.entryPoint = info.name == "main";
    const AstNode* block = firstChildKind(fn, "Block");
    if (block != nullptr) {
        result.body = buildBlock(*block, semantic);
    }
    return result;
}

}  // namespace

MirModule buildMacroIr(const AstNode& root, const SemanticResult& semantic,
                       const std::string& sourcePath) {
    MirModule module;
    module.sourcePath = sourcePath;

    std::vector<std::string> externalNames;
    for (const auto& item : semantic.functions) {
        if (item.second.builtin) {
            externalNames.push_back(item.first);
        }
    }
    std::sort(externalNames.begin(), externalNames.end());
    for (const std::string& name : externalNames) {
        module.externals.push_back(semantic.functions.at(name));
    }

    for (const auto& child : root.children) {
        if (child->kind == "ConstDecl" || child->kind == "VarDecl") {
            buildGlobalDecls(module.globals, *child, semantic);
        } else if (child->kind == "FuncDef") {
            module.functions.push_back(buildFunction(*child, semantic));
        }
    }

    return module;
}
void writeMacroIrXml(std::ostream& out, const AstNode& root, const SemanticResult& semantic,
                     const std::string& sourcePath) {
    MirModule module = buildMacroIr(root, semantic, sourcePath);
    writeMacroIrXml(out, module);
}

}  // namespace mc

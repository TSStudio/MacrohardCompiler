#pragma once

#include <iosfwd>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast.h"
#include "semantic.h"
#include "source.h"
#include "type.h"

namespace mc {

using MirMetadata = std::unordered_map<std::string, std::string>;

struct MirExpr;
struct MirStmt;
struct MirInit;

using MirExprPtr = std::unique_ptr<MirExpr>;
using MirStmtPtr = std::unique_ptr<MirStmt>;
using MirInitPtr = std::unique_ptr<MirInit>;

enum class MirExprKind {
    Const,
    String,
    Address,
    Load,
    Unary,
    Cast,
    Binary,
    Select,
    VectorConstruct,
    VectorSplat,
    VectorExtract,
    VectorInsert,
    VectorDot,
    WideMulMod,
    ArithmeticRecurrence,
    VectorMapReduce,
    CountTrailingZeros,
    Call,
};

enum class MirStmtKind {
    Nop,
    Local,
    Store,
    Eval,
    VectorMulAdd,
    VectorFill,
    VectorAxpy,
    VectorDivAdd,
    ParallelFor,
    If,
    While,
    Break,
    Continue,
    Return,
    Block,
};

enum class MirInitKind {
    Expr,
    List,
};

struct MirAddress {
    SourceLocation loc;
    std::string name;
    Type type;
    std::vector<MirExprPtr> indices;
    MirMetadata metadata;
};

struct MirExpr {
    MirExprKind kind = MirExprKind::Const;
    SourceLocation loc;
    Type type;
    std::string value;
    std::string op;
    std::string callee;
    std::unique_ptr<MirAddress> address;
    std::vector<MirExprPtr> operands;
    MirMetadata metadata;
};

struct MirInit {
    MirInitKind kind = MirInitKind::Expr;
    SourceLocation loc;
    MirExprPtr expr;
    std::vector<MirInitPtr> children;
    MirMetadata metadata;
};

struct MirDecl {
    SourceLocation loc;
    std::string name;
    Type type;
    bool isConst = false;
    MirInitPtr init;
    MirMetadata metadata;
};

struct MirStmt {
    MirStmtKind kind = MirStmtKind::Nop;
    SourceLocation loc;
    MirDecl local;
    std::unique_ptr<MirAddress> address;
    std::unique_ptr<MirAddress> sourceAddress;
    std::unique_ptr<MirAddress> coefficientAddress;
    MirExprPtr expr;
    MirExprPtr secondaryExpr;
    MirExprPtr condition;
    std::vector<MirExprPtr> operands;
    std::vector<ParameterInfo> captures;
    MirStmtPtr thenStmt;
    MirStmtPtr elseStmt;
    MirStmtPtr body;
    std::vector<MirStmtPtr> statements;
    MirMetadata metadata;
};

struct MirFunction {
    SourceLocation loc;
    std::string name;
    Type returnType;
    std::vector<ParameterInfo> params;
    MirStmtPtr body;
    MirMetadata metadata;
    bool entryPoint = false;
};

struct MirModule {
    std::string sourcePath;
    std::vector<FunctionInfo> externals;
    std::vector<MirDecl> globals;
    std::vector<MirFunction> functions;
    MirMetadata metadata;
};

MirModule buildMacroIr(const AstNode& root, const SemanticResult& semantic,
                       const std::string& sourcePath);
void writeMacroIrXml(std::ostream& out, const MirModule& module);

void writeMacroIrXml(std::ostream& out, const AstNode& root, const SemanticResult& semantic,
                     const std::string& sourcePath);

MirExprPtr cloneMirExpr(const MirExpr& expr);
std::unique_ptr<MirAddress> cloneMirAddress(const MirAddress& address);
MirStmtPtr cloneMirStmt(const MirStmt& stmt);
MirInitPtr cloneMirInit(const MirInit& init);

}  // namespace mc

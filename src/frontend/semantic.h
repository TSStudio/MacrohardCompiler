#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast.h"
#include "source.h"
#include "type.h"

namespace mc {

struct ParameterInfo {
    std::string name;
    Type type;
};

struct FunctionInfo {
    std::string name;
    Type returnType;
    std::vector<ParameterInfo> params;
    bool variadic = false;
    bool builtin = false;
};

struct SemanticResult {
    std::unordered_map<const AstNode*, Type> nodeTypes;
    std::unordered_map<const AstNode*, std::int64_t> vectorLaneIndices;
    std::unordered_map<std::string, FunctionInfo> functions;
    std::size_t sourceFunctionCount = 0;

    Type typeOf(const AstNode& node) const;
    std::int64_t vectorLaneOf(const AstNode& node) const;
};

class SemanticAnalyzer {
public:
    explicit SemanticAnalyzer(const SourceFile& source);

    SemanticResult analyze(const AstNode& root);

private:
    struct Symbol {
        std::string name;
        Type type;
        bool isConst = false;
        bool isGlobal = false;
        ConstValue constValue;
    };

    const SourceFile& source_;
    SemanticResult result_;
    std::vector<std::unordered_map<std::string, Symbol>> scopes_;
    std::unordered_map<std::string, bool> topLevelNames_;
    const FunctionInfo* currentFunction_ = nullptr;
    int loopDepth_ = 0;

    void addBuiltins();
    void declareFunctions(const AstNode& root);
    void analyzeGlobals(const AstNode& root);
    void analyzeFunctions(const AstNode& root);

    FunctionInfo functionSignature(const AstNode& node, bool builtin = false) const;
    Type parseTypeName(const std::string& name) const;
    Type typeFromDecl(const AstNode& def, Type base, bool param);

    void analyzeConstDecl(const AstNode& node, bool global);
    void analyzeVarDecl(const AstNode& node, bool global);
    void analyzeFunction(const AstNode& node);
    void analyzeBlock(const AstNode& node, bool createScope);
    void analyzeStmt(const AstNode& node);
    void analyzeInitializer(const AstNode& init, const Type& target, bool constantRequired);

    Type checkExpr(const AstNode& node);
    Type checkLValue(const AstNode& node, bool forWrite);
    Type checkCall(const AstNode& node);
    Type checkUnary(const AstNode& node);
    Type checkBinary(const AstNode& node);
    Type checkVectorConstruct(const AstNode& node);
    Type checkVectorSplat(const AstNode& node);
    Type checkVectorExtract(const AstNode& node);
    Type checkVectorInsert(const AstNode& node);

    ConstValue evalConstExpr(const AstNode& node);
    std::int64_t evalConstInt(const AstNode& node);

    void enterScope();
    void leaveScope();
    void declareSymbol(const Symbol& symbol, SourceLocation where);
    const Symbol* lookupSymbol(const std::string& name) const;

    std::string attr(const AstNode& node, const std::string& name) const;
    const AstNode* firstChildKind(const AstNode& node, const std::string& kind) const;
    bool hasChildKind(const AstNode& node, const std::string& kind) const;
    void setType(const AstNode& node, const Type& type);
    [[noreturn]] void error(SourceLocation where, const std::string& message) const;
};

}  // namespace mc

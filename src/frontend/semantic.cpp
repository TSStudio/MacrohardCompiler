#include "semantic.h"

#include <utility>

#include "diagnostic.h"
#include "source_type_syntax.h"

namespace mc {

Type SemanticResult::typeOf(const AstNode& node) const {
    auto it = nodeTypes.find(&node);
    if (it == nodeTypes.end()) {
        return Type::invalid();
    }
    return it->second;
}

std::int64_t SemanticResult::vectorLaneOf(const AstNode& node) const {
    auto it = vectorLaneIndices.find(&node);
    return it == vectorLaneIndices.end() ? -1 : it->second;
}

#if MC_FINAL_VEC_SUBSCRIPT
bool SemanticResult::isVectorSubscript(const AstNode& node) const {
    return vectorSubscriptBaseTypes.find(&node) != vectorSubscriptBaseTypes.end();
}

Type SemanticResult::vectorSubscriptBaseTypeOf(const AstNode& node) const {
    auto it = vectorSubscriptBaseTypes.find(&node);
    return it == vectorSubscriptBaseTypes.end() ? Type::invalid() : it->second;
}

std::size_t SemanticResult::vectorSubscriptArrayDepthOf(const AstNode& node) const {
    auto it = vectorSubscriptArrayDepths.find(&node);
    return it == vectorSubscriptArrayDepths.end() ? 0 : it->second;
}
#endif

SemanticAnalyzer::SemanticAnalyzer(const SourceFile& source) : source_(source) {}

SemanticResult SemanticAnalyzer::analyze(const AstNode& root) {
    result_ = {};
    scopes_.clear();
    topLevelNames_.clear();
    currentFunction_ = nullptr;
    loopDepth_ = 0;

    addBuiltins();
    enterScope();
    declareFunctions(root);
    analyzeGlobals(root);
    analyzeFunctions(root);
    leaveScope();
    return result_;
}

void SemanticAnalyzer::addBuiltins() {
    auto add = [&](std::string name, Type ret, std::vector<Type> params,
                   bool variadic = false,
                   bool instrumentationBarrier = false) {
        FunctionInfo fn;
        fn.name = std::move(name);
        fn.returnType = std::move(ret);
        fn.variadic = variadic;
        fn.builtin = true;
        fn.instrumentationBarrier = instrumentationBarrier;
        for (std::size_t i = 0; i < params.size(); ++i) {
            fn.params.push_back({"arg" + std::to_string(i), params[i]});
        }
        result_.functions.emplace(fn.name, std::move(fn));
    };

    Type intArray = Type::intType();
    intArray.dims.push_back(-1);
    Type floatArray = Type::floatType();
    floatArray.dims.push_back(-1);

    add("getint", Type::intType(), {});
    add("getch", Type::intType(), {});
    add("getfloat", Type::floatType(), {});
    add("getarray", Type::intType(), {intArray});
    add("getfarray", Type::intType(), {floatArray});
    add("putint", Type::voidType(), {Type::intType()});
    add("putch", Type::voidType(), {Type::intType()});
    add("putfloat", Type::voidType(), {Type::floatType()});
    add("putarray", Type::voidType(), {Type::intType(), intArray});
    add("putfarray", Type::voidType(), {Type::intType(), floatArray});
    add("putf", Type::voidType(), {Type::stringType()}, true);
    add("starttime", Type::voidType(), {}, false, true);
    add("stoptime", Type::voidType(), {}, false, true);
}

void SemanticAnalyzer::declareFunctions(const AstNode& root) {
    std::size_t mainCount = 0;
    for (const auto& child : root.children) {
        if (child->kind != "FuncDef") {
            continue;
        }
        FunctionInfo fn = functionSignature(*child);
        if (result_.functions.find(fn.name) != result_.functions.end() ||
            topLevelNames_.find(fn.name) != topLevelNames_.end()) {
            error(child->range.begin, "duplicate top-level function `" + fn.name + "`");
        }
        topLevelNames_[fn.name] = true;
        result_.functions.emplace(fn.name, fn);
        ++result_.sourceFunctionCount;

        if (fn.name == "main") {
            ++mainCount;
            if (fn.returnType != Type::intType() || !fn.params.empty()) {
                error(child->range.begin, "`main` must have signature int main()");
            }
        }
    }

    if (mainCount != 1) {
        error(root.range.begin, "program must define exactly one int main()");
    }
}

void SemanticAnalyzer::analyzeGlobals(const AstNode& root) {
    for (const auto& child : root.children) {
        if (child->kind == "ConstDecl") {
            analyzeConstDecl(*child, true);
        } else if (child->kind == "VarDecl") {
            analyzeVarDecl(*child, true);
        }
    }
}

void SemanticAnalyzer::analyzeFunctions(const AstNode& root) {
    for (const auto& child : root.children) {
        if (child->kind == "FuncDef") {
            analyzeFunction(*child);
        }
    }
}

FunctionInfo SemanticAnalyzer::functionSignature(const AstNode& node, bool builtin) const {
    FunctionInfo fn;
    fn.name = attr(node, "name");
    fn.returnType = parseTypeName(attr(node, "return"));
    fn.builtin = builtin;

    const AstNode* params = firstChildKind(node, "Params");
    if (params != nullptr) {
        for (const auto& param : params->children) {
            ParameterInfo info;
            info.name = attr(*param, "name");
            info.type = parseTypeName(attr(*param, "type"));
            for (const auto& dim : param->children) {
                if (dim->kind == "ArrayDim") {
                    info.type.dims.push_back(attr(*dim, "omitted") == "true" ? -1 : -2);
                }
            }
            fn.params.push_back(std::move(info));
        }
    }
    return fn;
}

Type SemanticAnalyzer::parseTypeName(const std::string& name) const {
    return decodeAstType(name);
}

Type SemanticAnalyzer::typeFromDecl(const AstNode& def, Type base, bool param) {
    Type type = std::move(base);
    bool first = true;
    for (const auto& child : def.children) {
        if (child->kind != "ArrayDim") {
            continue;
        }
        if (attr(*child, "omitted") == "true") {
            if (!param || !first) {
                error(child->range.begin, "only the first function parameter array dimension may be omitted");
            }
            type.dims.push_back(-1);
        } else {
            if (child->children.empty()) {
                error(child->range.begin, "array dimension is missing");
            }
            std::int64_t value = evalConstInt(*child->children.front());
            if (value < 0) {
                error(child->range.begin, "array dimension must be non-negative");
            }
            type.dims.push_back(value);
        }
        first = false;
    }
    return type;
}

void SemanticAnalyzer::analyzeConstDecl(const AstNode& node, bool global) {
    Type base = parseTypeName(attr(node, "type"));
    if (!base.isValid() || base.isVoid()) {
        error(node.range.begin, "invalid constant declaration type");
    }
    for (const auto& child : node.children) {
        if (child->kind != "ConstDef") {
            continue;
        }
        std::string name = attr(*child, "name");
        if (global && topLevelNames_.find(name) != topLevelNames_.end()) {
            error(child->range.begin, "duplicate top-level symbol `" + name + "`");
        }
        if (global) {
            topLevelNames_[name] = true;
        }
        Type type = typeFromDecl(*child, base, false);
        setType(*child, type);

        const AstNode* init = nullptr;
        for (const auto& part : child->children) {
            if (part->kind == "ConstInitExpr" || part->kind == "ConstInitList") {
                init = part.get();
                break;
            }
        }
        if (init == nullptr) {
            error(child->range.begin, "const definition requires an initializer");
        }
        analyzeInitializer(*init, type, true);

        ConstValue value = ConstValue::unknown();
        if (!type.isArray() && init->kind == "ConstInitExpr" && !init->children.empty()) {
            value = evalConstExpr(*init->children.front());
            if (value.known && type.scalar == ScalarKind::Int) {
                value = ConstValue::integer(value.asInt());
            } else if (value.known && type.scalar == ScalarKind::Float) {
                value = ConstValue::floating(value.asFloat());
            }
        }

        declareSymbol({name, type, true, global, value}, child->range.begin);
    }
}

void SemanticAnalyzer::analyzeVarDecl(const AstNode& node, bool global) {
    Type base = parseTypeName(attr(node, "type"));
    if (!base.isValid() || base.isVoid()) {
        error(node.range.begin, "invalid variable declaration type");
    }
    for (const auto& child : node.children) {
        if (child->kind != "VarDef") {
            continue;
        }
        std::string name = attr(*child, "name");
        if (global && topLevelNames_.find(name) != topLevelNames_.end()) {
            error(child->range.begin, "duplicate top-level symbol `" + name + "`");
        }
        if (global) {
            topLevelNames_[name] = true;
        }
        Type type = typeFromDecl(*child, base, false);
        setType(*child, type);

        const AstNode* init = nullptr;
        for (const auto& part : child->children) {
            if (part->kind == "InitExpr" || part->kind == "InitList") {
                init = part.get();
                break;
            }
        }
        if (init != nullptr) {
            analyzeInitializer(*init, type, global);
        }
        declareSymbol({name, type, false, global, ConstValue::unknown()}, child->range.begin);
    }
}

void SemanticAnalyzer::analyzeFunction(const AstNode& node) {
    std::string name = attr(node, "name");
    auto found = result_.functions.find(name);
    if (found == result_.functions.end()) {
        error(node.range.begin, "internal error: function was not declared");
    }

    FunctionInfo full = functionSignature(node);
    const AstNode* params = firstChildKind(node, "Params");
    if (params != nullptr) {
        for (std::size_t i = 0; i < params->children.size(); ++i) {
            Type parameterBase = full.params[i].type;
            // functionSignature() records placeholder dimensions so calls can be
            // declared before bodies are analyzed. Rebuild those dimensions from
            // the real ConstExp nodes, while preserving a vector element's lanes.
            parameterBase.dims.clear();
            Type paramType = typeFromDecl(*params->children[i], parameterBase, true);
            full.params[i].type = paramType;
            setType(*params->children[i], paramType);
        }
    }
    found->second = full;
    currentFunction_ = &found->second;

    enterScope();
    for (const ParameterInfo& param : currentFunction_->params) {
        declareSymbol({param.name, param.type, false, false, ConstValue::unknown()}, node.range.begin);
    }

    const AstNode* block = firstChildKind(node, "Block");
    if (block == nullptr) {
        error(node.range.begin, "function body is missing");
    }
    analyzeBlock(*block, false);

    leaveScope();
    currentFunction_ = nullptr;
}

}  // namespace mc

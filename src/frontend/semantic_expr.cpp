#include "semantic.h"

#include "diagnostic.h"
#include "source_type_syntax.h"

namespace mc {
Type SemanticAnalyzer::checkExpr(const AstNode& node) {
    if (node.kind == "ConstExp" || node.kind == "Cond" || node.kind == "ParenExpr") {
        Type type = checkExpr(*node.children.front());
        setType(node, type);
        return type;
    }
    if (node.kind == "IntLiteral") {
        setType(node, Type::intType());
        return Type::intType();
    }
    if (node.kind == "FloatLiteral") {
        setType(node, Type::floatType());
        return Type::floatType();
    }
    if (node.kind == "StringLiteral") {
        setType(node, Type::stringType());
        return Type::stringType();
    }
    if (node.kind == "LVal") {
        return checkLValue(node, false);
    }
    if (node.kind == "CallExpr") {
        return checkCall(node);
    }
    if (node.kind == "UnaryExpr") {
        return checkUnary(node);
    }
    if (node.kind == "BinaryExpr") {
        return checkBinary(node);
    }
    if (node.kind == "VectorConstructExpr") return checkVectorConstruct(node);
    if (node.kind == "VectorSplatExpr") return checkVectorSplat(node);
    if (node.kind == "VectorExtractExpr") return checkVectorExtract(node);
    if (node.kind == "VectorInsertExpr") return checkVectorInsert(node);
    if (node.kind == "VectorDotExpr") return checkVectorDot(node);
    error(node.range.begin, "unknown expression kind `" + node.kind + "`");
}

Type SemanticAnalyzer::checkLValue(const AstNode& node, bool forWrite) {
    std::string name = attr(node, "name");
    const Symbol* symbol = lookupSymbol(name);
    if (symbol == nullptr) {
        error(node.range.begin, "use of undeclared identifier `" + name + "`");
    }
    if (forWrite && symbol->isConst) {
        error(node.range.begin, "cannot assign to const `" + name + "`");
    }
    for (const auto& index : node.children) {
        if (index->kind != "Index") {
            continue;
        }
        Type indexType = checkExpr(*index->children.front());
        if (!indexType.isNumeric()) {
            error(index->range.begin, "array index must be numeric");
        }
    }
#if MC_FINAL_VEC_SUBSCRIPT
    // FINAL_VEC_SUBSCRIPT_TEMPLATE: an array-of-vector consumes all array
    // dimensions first; one additional Index then selects a vector lane.
    const std::size_t arrayDepth = symbol->type.dims.size();
    if (symbol->type.vectorLanes > 1 && node.children.size() == arrayDepth + 1) {
        Type vector = symbol->type.elementAfter(arrayDepth);
        const AstNode& laneExpr = *node.children.back()->children.front();
        Type laneType = result_.typeOf(laneExpr);
        if (laneType != Type::intType()) {
            error(laneExpr.range.begin, "vector lane index must be an integer");
        }
        ConstValue laneValue = evalConstExpr(laneExpr);
        std::int64_t lane = -1;
        if (laneValue.known) {
            lane = laneValue.asInt();
            if (lane < 0 || static_cast<std::size_t>(lane) >= vector.vectorLanes) {
                error(laneExpr.range.begin, "vector lane index is out of range");
            }
        } else {
#if !MC_FINAL_VEC_DYNAMIC_LANE
            error(laneExpr.range.begin,
                  "dynamic vector lane requires MC_FINAL_VEC_DYNAMIC_LANE");
#endif
        }
        result_.vectorLaneIndices[&node] = lane;
        result_.vectorSubscriptBaseTypes[&node] = vector;
        result_.vectorSubscriptArrayDepths[&node] = arrayDepth;
        Type result = vector.vectorElement();
        setType(node, result);
        return result;
    }
#endif
    Type type = symbol->type.elementAfter(node.children.size());
    if (!type.isValid()) {
        error(node.range.begin, "too many indices for `" + name + "`");
    }
    if (forWrite && type.isArray()) {
        error(node.range.begin, "assignment target must be a scalar element");
    }
    setType(node, type);
    return type;
}

Type SemanticAnalyzer::checkCall(const AstNode& node) {
    std::string callee = attr(node, "callee");
    auto found = result_.functions.find(callee);
    if (found == result_.functions.end()) {
        error(node.range.begin, "call to undeclared function `" + callee + "`");
    }
    const FunctionInfo& fn = found->second;
    const AstNode* args = firstChildKind(node, "Args");
    std::size_t argCount = args == nullptr ? 0 : args->children.size();
    if ((!fn.variadic && argCount != fn.params.size()) ||
        (fn.variadic && argCount < fn.params.size())) {
        error(node.range.begin, "wrong number of arguments in call to `" + callee + "`");
    }
    if (args != nullptr) {
        for (std::size_t i = 0; i < args->children.size(); ++i) {
            Type actual = checkExpr(*args->children[i]);
            if (i < fn.params.size()) {
                Type expected = fn.params[i].type;
                if (!canAssign(expected, actual)) {
                    error(args->children[i]->range.begin, "argument type " + actual.str() +
                                                              " does not match parameter type " +
                                                              expected.str());
                }
            } else if (!actual.isNumeric()) {
                error(args->children[i]->range.begin, "variadic argument must be numeric");
            }
        }
    }
    setType(node, fn.returnType);
    return fn.returnType;
}

Type SemanticAnalyzer::checkUnary(const AstNode& node) {
    std::string op = attr(node, "op");
    Type operand = checkExpr(*node.children.front());
    if (!operand.isNumeric() && !operand.isVector()) {
        error(node.range.begin, "unary operator `" + op + "` requires a numeric operand");
    }
    if (operand.isVector() && op == "!") {
        error(node.range.begin, "vector logical-not semantics are not specified");
    }
    Type result = op == "!" ? Type::intType() : operand;
    setType(node, result);
    return result;
}

Type SemanticAnalyzer::checkBinary(const AstNode& node) {
    std::vector<const AstNode*> leftSpine;
    const AstNode* cursor = &node;
    while (cursor->kind == "BinaryExpr") {
        leftSpine.push_back(cursor);
        cursor = cursor->children.at(0).get();
    }

    Type accumulated = checkExpr(*cursor);
    for (auto it = leftSpine.rbegin(); it != leftSpine.rend(); ++it) {
        const AstNode& binary = **it;
        std::string op = attr(binary, "op");
        Type rhs = checkExpr(*binary.children.at(1));
        Type result = Type::invalid();
        if (op == "&&" || op == "||") {
            if (!accumulated.isNumeric() || !rhs.isNumeric()) {
                error(binary.range.begin, "logical operator `" + op + "` requires numeric operands");
            }
            result = Type::intType();
        } else if (op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" ||
                   op == ">=") {
            if (!accumulated.isNumeric() || !rhs.isNumeric()) {
                error(binary.range.begin,
                      "comparison operator `" + op + "` requires numeric operands");
            }
            result = Type::intType();
        } else if (op == "%") {
            if (accumulated.scalar != ScalarKind::Int || rhs.scalar != ScalarKind::Int ||
                !accumulated.isScalar() || !rhs.isScalar()) {
                error(binary.range.begin, "operator `%` requires integer operands");
            }
            result = Type::intType();
        } else {
            const bool integerVectorScalarDivision =
                op == "/" && accumulated.isVector() &&
                accumulated.scalar == ScalarKind::Int && rhs == Type::intType();
            result = integerVectorScalarDivision ? accumulated
                                                 : commonNumericType(accumulated, rhs);
            if (!result.isValid()) {
                error(binary.range.begin,
                      "arithmetic operator `" + op + "` requires numeric operands");
            }
        }
        setType(binary, result);
        accumulated = result;
    }
    return accumulated;
}

Type SemanticAnalyzer::checkVectorConstruct(const AstNode& node) {
    Type element = Type::invalid();
    for (const auto& child : node.children) {
        Type lane = checkExpr(*child);
        if (!lane.isNumeric()) {
            error(child->range.begin, "vector constructor lanes must be scalar numeric values");
        }
        element = element.isValid() ? commonNumericType(element, lane) : lane;
        if (!element.isValid()) {
            error(child->range.begin, "vector constructor lane types are incompatible");
        }
    }
    Type result = Type::fixedVector(element.scalar, node.children.size());
    if (!isPreparedVectorType(result)) {
        error(node.range.begin,
              "vector constructor must produce a prepared 64-bit or 128-bit vector");
    }
    setType(node, result);
    return result;
}

Type SemanticAnalyzer::checkVectorSplat(const AstNode& node) {
    Type value = checkExpr(*node.children.at(0));
    Type laneType = checkExpr(*node.children.at(1));
    if (!value.isNumeric()) {
        error(node.children.at(0)->range.begin, "vector splat value must be scalar numeric");
    }
    if (laneType != Type::intType()) {
        error(node.children.at(1)->range.begin, "vector splat lane count must be an integer");
    }
    std::int64_t lanes = evalConstInt(*node.children.at(1));
    if (lanes < 0) error(node.children.at(1)->range.begin, "negative vector lane count");
    Type result = Type::fixedVector(value.scalar, static_cast<std::size_t>(lanes));
    if (!isPreparedVectorType(result)) {
        error(node.range.begin, "vector splat must produce a prepared 64-bit or 128-bit vector");
    }
    setType(node, result);
    return result;
}

Type SemanticAnalyzer::checkVectorExtract(const AstNode& node) {
    Type vector = checkExpr(*node.children.at(0));
    Type indexType = checkExpr(*node.children.at(1));
    if (!vector.isVector()) {
        error(node.children.at(0)->range.begin, "vector extract requires a vector operand");
    }
    if (indexType != Type::intType()) {
        error(node.children.at(1)->range.begin, "vector lane index must be an integer");
    }
    std::int64_t index = evalConstInt(*node.children.at(1));
    if (index < 0 || static_cast<std::size_t>(index) >= vector.vectorLanes) {
        error(node.children.at(1)->range.begin, "vector lane index is out of range");
    }
    result_.vectorLaneIndices[&node] = index;
    Type result = vector.vectorElement();
    setType(node, result);
    return result;
}

Type SemanticAnalyzer::checkVectorInsert(const AstNode& node) {
    Type vector = checkExpr(*node.children.at(0));
    Type indexType = checkExpr(*node.children.at(1));
    Type value = checkExpr(*node.children.at(2));
    if (!vector.isVector()) {
        error(node.children.at(0)->range.begin, "vector insert requires a vector operand");
    }
    if (indexType != Type::intType()) {
        error(node.children.at(1)->range.begin, "vector lane index must be an integer");
    }
    std::int64_t index = evalConstInt(*node.children.at(1));
    if (index < 0 || static_cast<std::size_t>(index) >= vector.vectorLanes) {
        error(node.children.at(1)->range.begin, "vector lane index is out of range");
    }
    result_.vectorLaneIndices[&node] = index;
    if (!canAssign(vector.vectorElement(), value)) {
        error(node.children.at(2)->range.begin, "inserted value does not match vector element type");
    }
    setType(node, vector);
    return vector;
}

Type SemanticAnalyzer::checkVectorDot(const AstNode& node) {
    if (node.children.size() != 2) {
        error(node.range.begin, "vector dot product requires exactly two operands");
    }
    Type lhs = checkExpr(*node.children[0]);
    Type rhs = checkExpr(*node.children[1]);
    if (!lhs.isVector() || !rhs.isVector()) {
        error(node.range.begin, "vector dot product requires vector operands");
    }
    Type common = commonNumericType(lhs, rhs);
    if (!common.isVector()) {
        error(node.range.begin,
              "vector dot-product operands must have compatible element and lane types");
    }
    Type result = common.vectorElement();
    setType(node, result);
    return result;
}

}  // namespace mc

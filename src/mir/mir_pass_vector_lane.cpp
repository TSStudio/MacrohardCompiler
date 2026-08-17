#include "mir_pass_support.h"

#include <set>
#include <unordered_map>

namespace mc::mir_detail {
namespace {

struct TrackedVector {
    MirExprPtr expression;
    std::set<std::string> dependencies;
};

using VectorEnvironment = std::unordered_map<std::string, TrackedVector>;

VectorEnvironment cloneEnvironment(const VectorEnvironment& source) {
    VectorEnvironment clone;
    for (const auto& [name, tracked] : source) {
        TrackedVector copy;
        copy.expression = cloneMirExpr(*tracked.expression);
        copy.dependencies = tracked.dependencies;
        clone.emplace(name, std::move(copy));
    }
    return clone;
}

std::size_t vectorExpressionCost(const MirExpr& expression) {
    std::size_t cost = 1;
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            cost += vectorExpressionCost(*index);
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        cost += vectorExpressionCost(*operand);
    }
    return cost;
}

bool collectValueDependencies(const MirExpr& expression,
                              const std::set<std::string>& trackableNames,
                              std::set<std::string>& dependencies) {
    if (expression.kind == MirExprKind::Call || expression.kind == MirExprKind::Address) {
        return false;
    }
    if (expression.kind == MirExprKind::Load) {
        if (!expression.address ||
            trackableNames.count(expression.address->name) == 0) {
            return false;
        }
        dependencies.insert(expression.address->name);
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            if (!collectValueDependencies(*index, trackableNames, dependencies)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        if (!collectValueDependencies(*operand, trackableNames, dependencies)) {
            return false;
        }
    }
    return true;
}

void invalidateDependency(VectorEnvironment& environment, const std::string& name) {
    for (auto it = environment.begin(); it != environment.end();) {
        if (it->first == name || it->second.dependencies.count(name) != 0) {
            it = environment.erase(it);
        } else {
            ++it;
        }
    }
}

bool parseStaticLane(const MirExpr& expression, std::size_t& lane) {
    if (expression.value.empty()) return false;
    std::int64_t parsed = 0;
    if (!parseExactInt(expression.value, parsed) || parsed < 0) return false;
    lane = static_cast<std::size_t>(parsed);
    return true;
}

MirExprPtr makeVectorExtract(const MirExpr& vector, std::size_t lane,
                             const Type& elementType, SourceLocation location) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::VectorExtract;
    result->loc = location;
    result->type = elementType;
    result->value = std::to_string(lane);
    result->operands.push_back(cloneMirExpr(vector));
    return result;
}

MirExprPtr demandLaneOrCloneScalar(const MirExpr& operand, std::size_t lane,
                                   SourceLocation location) {
    if (!operand.type.isVector()) return cloneMirExpr(operand);
    return makeVectorExtract(operand, lane, operand.type.vectorElement(), location);
}

MirExprPtr makeVectorSplat(const Type& type, MirExprPtr value,
                           SourceLocation location) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::VectorSplat;
    result->loc = location;
    result->type = type;
    result->operands.push_back(std::move(value));
    result->metadata["vector_lane_simplify"] = "identity-v1";
    return result;
}

bool isUniformIntegerVectorConstant(const MirExpr& expression,
                                    std::int64_t expected) {
    if (!expression.type.isVector() ||
        expression.type.scalar != ScalarKind::Int) {
        return false;
    }
    if (expression.kind == MirExprKind::VectorSplat) {
        return expression.operands.size() == 1 &&
               isScalarConst(*expression.operands.front()) &&
               expression.operands.front()->type.scalar == ScalarKind::Int &&
               intValue(*expression.operands.front()) == expected;
    }
    return expression.kind == MirExprKind::VectorConstruct &&
           expression.operands.size() == expression.type.vectorLanes &&
           std::all_of(expression.operands.begin(), expression.operands.end(),
                       [&](const MirExprPtr& lane) {
                           return lane && isScalarConst(*lane) &&
                                  lane->type.scalar == ScalarKind::Int &&
                                  intValue(*lane) == expected;
                       });
}

bool simplifyVectorExpression(MirExprPtr& expression);

bool simplifyVectorExtract(MirExprPtr& expression) {
    if (expression->kind != MirExprKind::VectorExtract ||
        expression->operands.size() != 1) {
        return false;
    }
    std::size_t lane = 0;
    if (!parseStaticLane(*expression, lane)) return false;
    MirExpr& vector = *expression->operands.front();
    if (!vector.type.isVector() || lane >= vector.type.vectorLanes) return false;

    if (vector.kind == MirExprKind::VectorConstruct &&
        vector.operands.size() == vector.type.vectorLanes) {
        if (vector.operands[lane]->type != expression->type) return false;
        for (std::size_t index = 0; index < vector.operands.size(); ++index) {
            if (index != lane && exprHasSideEffects(*vector.operands[index])) return false;
        }
        expression = std::move(vector.operands[lane]);
        expression->metadata["vector_lane_simplify"] = "construct-extract-v1";
        return true;
    }
    if (vector.kind == MirExprKind::VectorSplat && vector.operands.size() == 1) {
        if (vector.operands.front()->type != expression->type) return false;
        expression = std::move(vector.operands.front());
        expression->metadata["vector_lane_simplify"] = "splat-extract-v1";
        return true;
    }
    if (vector.kind == MirExprKind::VectorInsert && vector.operands.size() == 2) {
        std::size_t insertedLane = 0;
        if (!parseStaticLane(vector, insertedLane)) return false;
        if (insertedLane == lane) {
            if (vector.operands[1]->type != expression->type) return false;
            if (exprHasSideEffects(*vector.operands[0])) return false;
            expression = std::move(vector.operands[1]);
            expression->metadata["vector_lane_simplify"] = "insert-forward-v1";
            return true;
        }
        if (exprHasSideEffects(*vector.operands[1])) return false;
        expression = makeVectorExtract(*vector.operands[0], lane, expression->type,
                                       expression->loc);
        expression->metadata["vector_lane_simplify"] = "insert-bypass-v1";
        return true;
    }
    if (vector.kind == MirExprKind::Unary && vector.operands.size() == 1 &&
        (vector.op == "+" || vector.op == "-")) {
        auto scalar = std::make_unique<MirExpr>();
        scalar->kind = MirExprKind::Unary;
        scalar->loc = expression->loc;
        scalar->type = expression->type;
        scalar->op = vector.op;
        scalar->operands.push_back(makeVectorExtract(
            *vector.operands[0], lane,
            vector.operands[0]->type.vectorElement(), expression->loc));
        scalar->metadata["vector_lane_simplify"] = "unary-demand-v1";
        expression = std::move(scalar);
        return true;
    }
    if (vector.kind == MirExprKind::Binary && vector.operands.size() == 2 &&
        (vector.op == "+" || vector.op == "-" || vector.op == "*" ||
         vector.op == "/" || vector.op == "&" || vector.op == "|" ||
         vector.op == "^")) {
        auto scalar = std::make_unique<MirExpr>();
        scalar->kind = MirExprKind::Binary;
        scalar->loc = expression->loc;
        scalar->type = expression->type;
        scalar->op = vector.op;
        scalar->operands.push_back(demandLaneOrCloneScalar(
            *vector.operands[0], lane, expression->loc));
        scalar->operands.push_back(demandLaneOrCloneScalar(
            *vector.operands[1], lane, expression->loc));
        scalar->metadata["vector_lane_simplify"] = "binary-demand-v1";
        expression = std::move(scalar);
        return true;
    }
    return false;
}

bool simplifyVectorInsert(MirExprPtr& expression) {
    if (expression->kind != MirExprKind::VectorInsert ||
        expression->operands.size() != 2) {
        return false;
    }
    std::size_t lane = 0;
    if (!parseStaticLane(*expression, lane) || lane >= expression->type.vectorLanes) {
        return false;
    }
    MirExpr& base = *expression->operands[0];
    if (base.kind == MirExprKind::VectorConstruct &&
        base.operands.size() == expression->type.vectorLanes &&
        !exprHasSideEffects(base) && !exprHasSideEffects(*expression->operands[1])) {
        base.operands[lane] = std::move(expression->operands[1]);
        base.metadata["vector_lane_simplify"] = "construct-insert-v1";
        expression = std::move(expression->operands[0]);
        return true;
    }
    if (base.kind == MirExprKind::VectorInsert && base.operands.size() == 2) {
        std::size_t previousLane = 0;
        if (parseStaticLane(base, previousLane) && previousLane == lane &&
            !exprHasSideEffects(*base.operands[1])) {
            expression->operands[0] = std::move(base.operands[0]);
            expression->metadata["vector_lane_simplify"] = "overwrite-insert-v1";
            return true;
        }
    }
    return false;
}

bool simplifyVectorConstruct(MirExprPtr& expression) {
    if (expression->kind != MirExprKind::VectorConstruct ||
        !expression->type.isVector() ||
        expression->operands.size() != expression->type.vectorLanes) {
        return false;
    }
    const MirExpr* common = nullptr;
    for (std::size_t lane = 0; lane < expression->operands.size(); ++lane) {
        const MirExpr& operand = *expression->operands[lane];
        std::size_t extractedLane = 0;
        if (operand.kind != MirExprKind::VectorExtract ||
            operand.operands.size() != 1 ||
            !parseStaticLane(operand, extractedLane) || extractedLane != lane) {
            return false;
        }
        if (!common) {
            common = operand.operands.front().get();
        } else if (!sameVectorExpr(*common, *operand.operands.front())) {
            return false;
        }
    }
    if (!common || common->type != expression->type ||
        exprHasSideEffects(*common)) {
        return false;
    }
    expression = cloneMirExpr(*common);
    expression->metadata["vector_lane_simplify"] = "reconstruct-v1";
    return true;
}

bool simplifyVectorIdentity(MirExprPtr& expression) {
    if (expression->kind != MirExprKind::Binary || !expression->type.isVector() ||
        expression->operands.size() != 2) {
        return false;
    }
    MirExpr& lhs = *expression->operands[0];
    MirExpr& rhs = *expression->operands[1];
    const std::string& op = expression->op;
    auto replace = [&](std::size_t kept, const char* proof) {
        expression = std::move(expression->operands[kept]);
        expression->metadata["vector_lane_simplify"] = proof;
        return true;
    };
    if ((op == "+" || op == "|" || op == "^") &&
        isUniformIntegerVectorConstant(rhs, 0) &&
        !exprHasSideEffects(rhs)) {
        return replace(0, "right-uniform-zero-v1");
    }
    if (op == "+" && isUniformIntegerVectorConstant(lhs, 0) &&
        !exprHasSideEffects(lhs)) {
        return replace(1, "left-uniform-zero-v1");
    }
    if (op == "-" && isUniformIntegerVectorConstant(rhs, 0) &&
        !exprHasSideEffects(rhs)) {
        return replace(0, "subtract-uniform-zero-v1");
    }
    if ((op == "*" || op == "/") &&
        isUniformIntegerVectorConstant(rhs, 1) &&
        !exprHasSideEffects(rhs)) {
        return replace(0, op == "*" ? "right-uniform-one-v1"
                                    : "divide-uniform-one-v1");
    }
    if (op == "*" && isUniformIntegerVectorConstant(lhs, 1) &&
        !exprHasSideEffects(lhs)) {
        return replace(1, "left-uniform-one-v1");
    }
    if (op == "&" && isUniformIntegerVectorConstant(rhs, -1) &&
        !exprHasSideEffects(rhs)) {
        return replace(0, "right-uniform-all-ones-v1");
    }
    if (op == "&" && isUniformIntegerVectorConstant(lhs, -1) &&
        !exprHasSideEffects(lhs)) {
        return replace(1, "left-uniform-all-ones-v1");
    }
    if (op == "*" &&
        (isUniformIntegerVectorConstant(lhs, 0) ||
         isUniformIntegerVectorConstant(rhs, 0)) &&
        !exprHasSideEffects(lhs) && !exprHasSideEffects(rhs)) {
        expression = makeVectorSplat(expression->type,
                                     makeIntConst(expression->loc, 0),
                                     expression->loc);
        expression->metadata["vector_lane_simplify"] = "multiply-zero-v1";
        return true;
    }
    if (expression->type.scalar == ScalarKind::Int &&
        (op == "-" || op == "^") && sameVectorExpr(lhs, rhs) &&
        !exprHasSideEffects(lhs) && !exprHasSideEffects(rhs)) {
        expression = makeVectorSplat(expression->type,
                                     makeIntConst(expression->loc, 0),
                                     expression->loc);
        expression->metadata["vector_lane_simplify"] = "self-cancel-v1";
        return true;
    }
    return false;
}

bool simplifyVectorExpression(MirExprPtr& expression) {
    if (!expression) return false;
    bool changed = false;
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            changed |= simplifyVectorExpression(index);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        changed |= simplifyVectorExpression(operand);
    }
    bool localChange = false;
    do {
        localChange = simplifyVectorExtract(expression) ||
                      simplifyVectorInsert(expression) ||
                      simplifyVectorConstruct(expression) ||
                      simplifyVectorIdentity(expression);
        changed |= localChange;
        if (localChange) {
            for (MirExprPtr& operand : expression->operands) {
                changed |= simplifyVectorExpression(operand);
            }
        }
    } while (localChange);
    return changed;
}

bool rewriteExpression(MirExprPtr& expression, VectorEnvironment& environment) {
    if (!expression) return false;
    bool changed = false;
    if (expression->kind == MirExprKind::Load && expression->address &&
        expression->address->indices.empty() && expression->type.isVector()) {
        auto found = environment.find(expression->address->name);
        if (found != environment.end()) {
            expression = cloneMirExpr(*found->second.expression);
            expression->metadata["vector_lane_simplify"] = "local-forward-v1";
            changed = true;
        }
    }
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            changed |= rewriteExpression(index, environment);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        changed |= rewriteExpression(operand, environment);
    }
    changed |= simplifyVectorExpression(expression);
    return changed;
}

bool rewriteInitializer(MirInit& initializer, VectorEnvironment& environment) {
    bool changed = false;
    changed |= rewriteExpression(initializer.expr, environment);
    for (MirInitPtr& child : initializer.children) {
        changed |= rewriteInitializer(*child, environment);
    }
    return changed;
}

void rememberVector(const std::string& name, const Type& storedType,
                    const MirExpr& expression,
                    const std::set<std::string>& trackableNames,
                    VectorEnvironment& environment) {
    constexpr std::size_t kMaximumForwardedExpressionCost = 64;
    invalidateDependency(environment, name);
    // MacroIR represents implicit conversions at the consuming declaration or
    // store rather than as an expression node. Forward only an already exact
    // vector type so lane demand never erases a required element conversion.
    if (expression.type != storedType || !expression.type.isVector() ||
        exprHasSideEffects(expression) ||
        vectorExpressionCost(expression) > kMaximumForwardedExpressionCost) {
        return;
    }
    std::set<std::string> dependencies;
    if (!collectValueDependencies(expression, trackableNames, dependencies)) return;
    // Keeping a self-referential update (for example v = insert(v, lane, x)) in
    // the forwarding environment would recursively expand every later load of v.
    if (dependencies.count(name) != 0) return;
    TrackedVector tracked;
    tracked.expression = cloneMirExpr(expression);
    tracked.dependencies = std::move(dependencies);
    environment[name] = std::move(tracked);
}

bool rewriteStatement(MirStmt& statement, const std::set<std::string>& trackableNames,
                      VectorEnvironment& environment);

bool expressionContainsCall(const MirExprPtr& expression) {
    if (!expression) return false;
    if (expression->kind == MirExprKind::Call) return true;
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (expressionContainsCall(index)) return true;
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (expressionContainsCall(operand)) return true;
    }
    return false;
}

bool initializerContainsCall(const MirInit* initializer) {
    if (!initializer) return false;
    if (expressionContainsCall(initializer->expr)) return true;
    for (const MirInitPtr& child : initializer->children) {
        if (initializerContainsCall(child.get())) return true;
    }
    return false;
}

void collectEscapingMutations(const MirStmt& statement,
                              std::set<std::string> shadowedNames,
                              std::set<std::string>& mutations,
                              bool& containsCall) {
    containsCall |= initializerContainsCall(statement.local.init.get()) ||
                    expressionContainsCall(statement.expr) ||
                    expressionContainsCall(statement.secondaryExpr) ||
                    expressionContainsCall(statement.condition);
    for (const MirExprPtr& operand : statement.operands) {
        containsCall |= expressionContainsCall(operand);
    }

    if (statement.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : statement.statements) {
            collectEscapingMutations(*child, shadowedNames, mutations,
                                     containsCall);
            if (child->kind == MirStmtKind::Local) {
                shadowedNames.insert(child->local.name);
            }
        }
        return;
    }
    if (statement.kind == MirStmtKind::Store && statement.address &&
        shadowedNames.count(statement.address->name) == 0) {
        mutations.insert(statement.address->name);
    }
    if (statement.thenStmt) {
        collectEscapingMutations(*statement.thenStmt, shadowedNames, mutations,
                                 containsCall);
    }
    if (statement.elseStmt) {
        collectEscapingMutations(*statement.elseStmt, shadowedNames, mutations,
                                 containsCall);
    }
    if (statement.body) {
        collectEscapingMutations(*statement.body, shadowedNames, mutations,
                                 containsCall);
    }
    for (const MirStmtPtr& child : statement.statements) {
        collectEscapingMutations(*child, shadowedNames, mutations, containsCall);
    }
}

bool rewriteBlock(MirStmt& block, const std::set<std::string>& trackableNames,
                  VectorEnvironment& environment) {
    VectorEnvironment entryEnvironment = cloneEnvironment(environment);
    std::set<std::string> localNames;
    std::set<std::string> escapingMutations;
    bool containsCall = false;
    bool changed = false;
    for (MirStmtPtr& child : block.statements) {
        collectEscapingMutations(*child, localNames, escapingMutations,
                                 containsCall);
        changed |= rewriteStatement(*child, trackableNames, environment);
        if (child->kind == MirStmtKind::Local) {
            localNames.insert(child->local.name);
        }
    }

    for (const std::string& localName : localNames) {
        invalidateDependency(environment, localName);
        const auto saved = entryEnvironment.find(localName);
        if (saved == entryEnvironment.end() || containsCall ||
            escapingMutations.count(localName) != 0) {
            continue;
        }
        const bool dependencyChanged = std::any_of(
            saved->second.dependencies.begin(), saved->second.dependencies.end(),
            [&](const std::string& dependency) {
                return escapingMutations.count(dependency) != 0;
            });
        if (!dependencyChanged) {
            TrackedVector restored;
            restored.expression = cloneMirExpr(*saved->second.expression);
            restored.dependencies = saved->second.dependencies;
            environment[localName] = std::move(restored);
        }
    }
    return changed;
}

bool expressionHasSideEffects(const MirExprPtr& expression) {
    return expression && exprHasSideEffects(*expression);
}

bool addressHasSideEffects(const std::unique_ptr<MirAddress>& address) {
    if (!address) return false;
    for (const MirExprPtr& index : address->indices) {
        if (exprHasSideEffects(*index)) return true;
    }
    return false;
}

bool statementEvaluatesSideEffects(const MirStmt& statement) {
    if (statement.local.init && initHasSideEffects(*statement.local.init)) return true;
    if (addressHasSideEffects(statement.address) ||
        addressHasSideEffects(statement.sourceAddress) ||
        addressHasSideEffects(statement.coefficientAddress)) {
        return true;
    }
    if (expressionHasSideEffects(statement.expr) ||
        expressionHasSideEffects(statement.secondaryExpr) ||
        expressionHasSideEffects(statement.condition)) {
        return true;
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (exprHasSideEffects(*operand)) return true;
    }
    return false;
}

bool rewriteStatement(MirStmt& statement, const std::set<std::string>& trackableNames,
                      VectorEnvironment& environment) {
    bool changed = false;
    if (statement.kind == MirStmtKind::Block) {
        return rewriteBlock(statement, trackableNames, environment);
    }
    if (statement.kind == MirStmtKind::If) {
        if (expressionHasSideEffects(statement.condition)) environment.clear();
        changed |= rewriteExpression(statement.condition, environment);
        VectorEnvironment thenEnvironment = cloneEnvironment(environment);
        VectorEnvironment elseEnvironment = cloneEnvironment(environment);
        if (statement.thenStmt) {
            changed |= rewriteStatement(*statement.thenStmt, trackableNames,
                                        thenEnvironment);
        }
        if (statement.elseStmt) {
            changed |= rewriteStatement(*statement.elseStmt, trackableNames,
                                        elseEnvironment);
        }
        environment.clear();
        return changed;
    }
    if (statement.kind == MirStmtKind::While) {
        if (expressionHasSideEffects(statement.condition)) environment.clear();
        changed |= rewriteExpression(statement.condition, environment);
        // Values entering a loop are not invariant merely because no write has
        // been seen in source order: a later write becomes the next iteration's
        // input. Start each loop body with an empty environment and only forward
        // definitions established within that iteration.
        VectorEnvironment bodyEnvironment;
        if (statement.body) {
            changed |= rewriteStatement(*statement.body, trackableNames,
                                        bodyEnvironment);
        }
        environment.clear();
        return changed;
    }

    if (statementEvaluatesSideEffects(statement)) environment.clear();

    if (statement.local.init) {
        changed |= rewriteInitializer(*statement.local.init, environment);
    }
    if (statement.address) {
        for (MirExprPtr& index : statement.address->indices) {
            changed |= rewriteExpression(index, environment);
        }
    }
    if (statement.sourceAddress) {
        for (MirExprPtr& index : statement.sourceAddress->indices) {
            changed |= rewriteExpression(index, environment);
        }
    }
    if (statement.coefficientAddress) {
        for (MirExprPtr& index : statement.coefficientAddress->indices) {
            changed |= rewriteExpression(index, environment);
        }
    }
    changed |= rewriteExpression(statement.expr, environment);
    changed |= rewriteExpression(statement.secondaryExpr, environment);
    changed |= rewriteExpression(statement.condition, environment);
    for (MirExprPtr& operand : statement.operands) {
        changed |= rewriteExpression(operand, environment);
    }

    if (statement.kind == MirStmtKind::Local) {
        invalidateDependency(environment, statement.local.name);
        if (statement.local.type.isVector() && statement.local.init &&
            statement.local.init->expr) {
            rememberVector(statement.local.name, statement.local.type,
                           *statement.local.init->expr,
                           trackableNames, environment);
        }
    } else if (statement.kind == MirStmtKind::Store && statement.address) {
        const std::string name = statement.address->name;
        if (trackableNames.count(name) != 0) {
            invalidateDependency(environment, name);
        } else if (!statement.address->indices.empty()) {
            // Array parameters may alias any object supplied by the caller.
            environment.clear();
        }
        if (statement.address->indices.empty() &&
            statement.address->type.isVector() && statement.expr) {
            rememberVector(name, statement.address->type, *statement.expr,
                           trackableNames, environment);
        }
    }
    return changed;
}

void collectTrackableLocals(const MirStmt& statement,
                            std::set<std::string>& names) {
    if (statement.kind == MirStmtKind::Local &&
        (statement.local.type.isFirstClassValue() || statement.local.type.isArray())) {
        names.insert(statement.local.name);
    }
    if (statement.thenStmt) collectTrackableLocals(*statement.thenStmt, names);
    if (statement.elseStmt) collectTrackableLocals(*statement.elseStmt, names);
    if (statement.body) collectTrackableLocals(*statement.body, names);
    for (const MirStmtPtr& child : statement.statements) {
        collectTrackableLocals(*child, names);
    }
}

class VectorLaneSimplifyPass final : public MirPass {
public:
    std::string name() const override { return "vector-lane-simplify"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirDecl& global : module.globals) {
            if (!global.init) continue;
            VectorEnvironment empty;
            changed |= rewriteInitializer(*global.init, empty);
        }
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> trackableNames;
            for (const MirDecl& global : module.globals) {
                trackableNames.insert(global.name);
            }
            for (const ParameterInfo& parameter : function.params) {
                if (parameter.type.isFirstClassValue()) {
                    trackableNames.insert(parameter.name);
                }
            }
            collectTrackableLocals(*function.body, trackableNames);
            VectorEnvironment environment;
            changed |= rewriteStatement(*function.body, trackableNames, environment);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(VectorLaneSimplifyPass)

}  // namespace mc::mir_detail

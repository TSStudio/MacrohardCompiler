#include "mir_pass_support.h"

#include <algorithm>
#include <set>

namespace mc::mir_detail {
namespace {

constexpr std::size_t kVectorLanes = 4;

void collectLocalArrays(const MirStmt& statement,
                        std::map<std::string, std::size_t>& counts) {
    if (statement.kind == MirStmtKind::Local &&
        !statement.local.type.dims.empty()) {
        ++counts[statement.local.name];
    }
    if (statement.thenStmt) collectLocalArrays(*statement.thenStmt, counts);
    if (statement.elseStmt) collectLocalArrays(*statement.elseStmt, counts);
    if (statement.body) collectLocalArrays(*statement.body, counts);
    for (const MirStmtPtr& child : statement.statements) {
        collectLocalArrays(*child, counts);
    }
}

void collectIndexedLoadNames(const MirExpr& expression,
                             std::set<std::string>& names) {
    if (expression.kind == MirExprKind::Load && expression.address &&
        !expression.address->indices.empty()) {
        names.insert(expression.address->name);
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            collectIndexedLoadNames(*index, names);
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        collectIndexedLoadNames(*operand, names);
    }
}

bool isLaneIndex(const MirExpr& expression, std::size_t lane,
                 const std::string& induction) {
    if (isScalarConst(expression)) {
        return intValue(expression) == static_cast<std::int64_t>(lane);
    }
    return isLoadOf(&expression, induction);
}

std::string laneExpressionKey(const MirExpr& expression, std::size_t lane,
                              const std::string& induction) {
    if (expression.kind == MirExprKind::Load && expression.address &&
        !expression.address->indices.empty()) {
        std::string result = "load:" + expression.address->name + "[";
        for (std::size_t index = 0;
             index + 1 < expression.address->indices.size(); ++index) {
            result += exprSummary(*expression.address->indices[index]) + ";";
        }
        const MirExpr& finalIndex = *expression.address->indices.back();
        result += isLaneIndex(finalIndex, lane, induction)
                      ? "lane"
                      : exprSummary(finalIndex);
        return result + "]";
    }
    std::string result = std::to_string(static_cast<int>(expression.kind)) +
                         ":" + expression.op + ":" + expression.value + "(";
    for (const MirExprPtr& operand : expression.operands) {
        result += laneExpressionKey(*operand, lane, induction) + ";";
    }
    return result + ")";
}

struct LaneBlockMatch {
    MirStmt* store = nullptr;
    MirStmt* latch = nullptr;
};

bool matchLaneBlock(MirStmt& block, LaneBlockMatch& result) {
    if (block.kind != MirStmtKind::Block) return false;
    std::vector<MirStmt*> statements;
    collectTransparentStatements(block, statements);
    std::set<std::string> transparentLocals;
    std::size_t storeIndex = 0;
    std::size_t latchIndex = 0;
    for (std::size_t index = 0; index < statements.size(); ++index) {
        MirStmt& statement = *statements[index];
        if (statement.kind == MirStmtKind::Eval &&
            (!statement.expr || !exprHasSideEffects(*statement.expr))) {
            continue;
        }
        if (statement.kind == MirStmtKind::Local &&
            statement.local.type.isScalar() &&
            (!statement.local.init ||
             (statement.local.init->kind == MirInitKind::Expr &&
              statement.local.init->expr &&
              !exprHasSideEffects(*statement.local.init->expr)))) {
            transparentLocals.insert(statement.local.name);
            continue;
        }
        if (statement.kind != MirStmtKind::Store || !statement.address ||
            !statement.expr) {
            return false;
        }
        if (statement.address->indices.empty()) {
            if (result.latch ||
                !isScalarAddressOf(statement.address.get(),
                                   statement.address->name)) {
                return false;
            }
            result.latch = &statement;
            latchIndex = index;
        } else {
            if (result.store) return false;
            result.store = &statement;
            storeIndex = index;
        }
    }
    if (!result.store || !result.latch || storeIndex >= latchIndex) return false;
    for (const std::string& local : transparentLocals) {
        if (exprReadsName(result.store->expr.get(), local) ||
            exprReadsName(result.latch->expr.get(), local)) {
            return false;
        }
        for (const MirExprPtr& index : result.store->address->indices) {
            if (exprReadsName(index.get(), local)) return false;
        }
    }
    return true;
}

MirExprPtr liftLaneExpression(const MirExpr& expression, std::size_t lane,
                              const std::string& induction,
                              const std::set<std::string>& vectorArrays,
                              const Type& vectorType) {
    if (!expression.type.isScalar() ||
        expression.type.scalar != vectorType.scalar) {
        return nullptr;
    }
    if (expression.kind == MirExprKind::Const) {
        auto result = std::make_unique<MirExpr>();
        result->kind = MirExprKind::VectorSplat;
        result->loc = expression.loc;
        result->type = vectorType;
        result->operands.push_back(cloneMirExpr(expression));
        return result;
    }
    if (expression.kind == MirExprKind::Load && expression.address) {
        if (!expression.address->indices.empty()) {
            const std::string& name = expression.address->name;
            if (!vectorArrays.count(name)) return nullptr;
            for (std::size_t index = 0;
                 index + 1 < expression.address->indices.size(); ++index) {
                if (exprReadsName(expression.address->indices[index].get(),
                                  induction)) {
                    return nullptr;
                }
            }
            if (!isLaneIndex(*expression.address->indices.back(), lane,
                             induction)) {
                return nullptr;
            }
            auto address = cloneMirAddress(*expression.address);
            address->type = vectorType;
            auto result = std::make_unique<MirExpr>();
            result->kind = MirExprKind::Load;
            result->loc = expression.loc;
            result->type = vectorType;
            result->address = std::move(address);
            return result;
        }
        if (expression.address->name == induction) return nullptr;
        auto result = std::make_unique<MirExpr>();
        result->kind = MirExprKind::VectorSplat;
        result->loc = expression.loc;
        result->type = vectorType;
        result->operands.push_back(cloneMirExpr(expression));
        return result;
    }
    if (expression.kind == MirExprKind::Unary &&
        (expression.op == "+" || expression.op == "-") &&
        expression.operands.size() == 1) {
        MirExprPtr operand = liftLaneExpression(
            *expression.operands.front(), lane, induction, vectorArrays,
            vectorType);
        if (!operand) return nullptr;
        auto result = std::make_unique<MirExpr>();
        result->kind = MirExprKind::Unary;
        result->loc = expression.loc;
        result->type = vectorType;
        result->op = expression.op;
        result->operands.push_back(std::move(operand));
        return result;
    }
    if (expression.kind == MirExprKind::Binary && expression.op == "-" &&
        expression.operands.size() == 2 &&
        isScalarConst(*expression.operands[0]) &&
        intValue(*expression.operands[0]) == 0) {
        MirExprPtr operand = liftLaneExpression(
            *expression.operands[1], lane, induction, vectorArrays, vectorType);
        if (!operand) return nullptr;
        auto result = std::make_unique<MirExpr>();
        result->kind = MirExprKind::Unary;
        result->loc = expression.loc;
        result->type = vectorType;
        result->op = "-";
        result->operands.push_back(std::move(operand));
        return result;
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2 ||
        (expression.op != "+" && expression.op != "-" &&
         expression.op != "*" && expression.op != "&" &&
         expression.op != "|" && expression.op != "^")) {
        return nullptr;
    }
    MirExprPtr lhs = liftLaneExpression(
        *expression.operands[0], lane, induction, vectorArrays, vectorType);
    MirExprPtr rhs = liftLaneExpression(
        *expression.operands[1], lane, induction, vectorArrays, vectorType);
    if (!lhs || !rhs) return nullptr;
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Binary;
    result->loc = expression.loc;
    result->type = vectorType;
    result->op = expression.op;
    result->operands.push_back(std::move(lhs));
    result->operands.push_back(std::move(rhs));
    return result;
}

bool tryBundle(std::vector<MirStmtPtr>& statements, std::size_t start,
               const std::set<std::string>& localArrays) {
    if (start + kVectorLanes > statements.size()) return false;
    std::vector<LaneBlockMatch> lanes(kVectorLanes);
    for (std::size_t lane = 0; lane < kVectorLanes; ++lane) {
        if (!statements[start + lane] ||
            !matchLaneBlock(*statements[start + lane], lanes[lane])) {
            return false;
        }
    }

    MirStmt* first = lanes.front().store;
    if (!first || !first->address || first->address->indices.empty() ||
        first->address->type.scalar != ScalarKind::Int ||
        !first->address->type.dims.empty() || !first->expr ||
        addressHasSideEffects(*first->address) ||
        exprHasSideEffects(*first->expr)) {
        return false;
    }
    const std::string destination = first->address->name;
    if (localArrays.count(destination) == 0) return false;

    std::set<std::string> indexedNames;
    collectIndexedLoadNames(*first->expr, indexedNames);
    if (indexedNames.empty() ||
        !std::all_of(indexedNames.begin(), indexedNames.end(),
                     [&](const std::string& name) {
                         return localArrays.count(name) != 0;
                     })) {
        return false;
    }

    const std::string induction = lanes.front().latch->address->name;
    if (induction.empty()) return false;
    std::vector<const MirExpr*> laneIndices;
    laneIndices.reserve(kVectorLanes);
    for (const LaneBlockMatch& lane : lanes) {
        MirStmt* store = lane.store;
        if (!store || !store->address || store->address->indices.empty()) {
            return false;
        }
        laneIndices.push_back(store->address->indices.back().get());
    }
    const bool allStaticLaneIndices = std::all_of(
        laneIndices.begin(), laneIndices.end(),
        [](const MirExpr* index) { return isScalarConst(*index); });
    const bool leadingStaticLane = isScalarConst(*laneIndices.front());
    if (!allStaticLaneIndices &&
        (!leadingStaticLane || intValue(*laneIndices.front()) != 0)) {
        return false;
    }
    std::vector<std::string> expressionKeys;
    expressionKeys.reserve(kVectorLanes);
    for (std::size_t lane = 0; lane < kVectorLanes; ++lane) {
        MirStmt* store = lanes[lane].store;
        if (!store || !store->address || !store->expr ||
            store->address->name != destination ||
            store->address->indices.size() != first->address->indices.size() ||
            addressHasSideEffects(*store->address) ||
            exprHasSideEffects(*store->expr)) {
            return false;
        }
        const MirExpr& laneIndex = *store->address->indices.back();
        MirStmt* latch = lanes[lane].latch;
        if (!isScalarAddressOf(latch->address.get(), induction)) return false;
        if (allStaticLaneIndices) {
            if (!isScalarConst(laneIndex) ||
                intValue(laneIndex) != static_cast<std::int64_t>(lane) ||
                !isScalarConst(*latch->expr) ||
                intValue(*latch->expr) != static_cast<std::int64_t>(lane + 1)) {
                return false;
            }
        } else if (lane == 0) {
            if (!isScalarConst(laneIndex) || intValue(laneIndex) != 0 ||
                !isScalarConst(*latch->expr) || intValue(*latch->expr) != 1) {
                return false;
            }
        } else {
            std::string step;
            if (!isLoadOf(&laneIndex, induction) ||
                !matchStepExpr(latch->expr.get(), induction, step) || step != "1") {
                return false;
            }
        }
        for (std::size_t index = 0; index + 1 < store->address->indices.size();
             ++index) {
            if (exprReadsName(store->address->indices[index].get(), induction)) {
                return false;
            }
            if (!sameVectorExpr(*store->address->indices[index],
                                *first->address->indices[index])) {
                return false;
            }
        }
        if (!isLaneIndex(laneIndex, lane, induction)) return false;
        std::set<std::string> laneNames;
        collectIndexedLoadNames(*store->expr, laneNames);
        if (laneNames != indexedNames) return false;
        expressionKeys.push_back(
            laneExpressionKey(*store->expr, lane, induction));
    }
    for (std::size_t lane = 1; lane < kVectorLanes; ++lane) {
        if (expressionKeys[lane] != expressionKeys.front()) return false;
    }

    const Type vectorType = Type::fixedVector(ScalarKind::Int, kVectorLanes);
    MirExprPtr vectorExpression = liftLaneExpression(
        *first->expr, 0, induction, indexedNames, vectorType);
    if (!vectorExpression) return false;

    auto vectorStore = std::make_unique<MirStmt>();
    vectorStore->kind = MirStmtKind::Store;
    vectorStore->loc = first->loc;
    vectorStore->metadata["fixed_vector_update"] =
        "lane-wise-pure-noalias-v1";
    vectorStore->address = cloneMirAddress(*first->address);
    vectorStore->address->type = vectorType;
    vectorStore->expr = std::move(vectorExpression);

    MirStmtPtr vectorLatch = makeScalarStore(
        lanes.back().latch->loc, induction, lanes.back().latch->address->type,
        makeIntConst(lanes.back().latch->loc,
                     static_cast<std::int64_t>(kVectorLanes)));
    statements.erase(statements.begin() + static_cast<std::ptrdiff_t>(start),
                     statements.begin() +
                         static_cast<std::ptrdiff_t>(start + kVectorLanes));
    statements.insert(statements.begin() + static_cast<std::ptrdiff_t>(start),
                      std::move(vectorStore));
    statements.insert(statements.begin() +
                          static_cast<std::ptrdiff_t>(start + 1),
                      std::move(vectorLatch));
    return true;
}

bool vectorizeStmt(MirStmt& statement,
                   const std::set<std::string>& localArrays) {
    bool changed = false;
    if (statement.thenStmt) changed |= vectorizeStmt(*statement.thenStmt, localArrays);
    if (statement.elseStmt) changed |= vectorizeStmt(*statement.elseStmt, localArrays);
    if (statement.body) changed |= vectorizeStmt(*statement.body, localArrays);
    for (MirStmtPtr& child : statement.statements) {
        changed |= vectorizeStmt(*child, localArrays);
    }
    for (std::size_t index = 0; index < statement.statements.size();) {
        if (tryBundle(statement.statements, index, localArrays)) {
            changed = true;
            ++index;
        } else {
            ++index;
        }
    }
    return changed;
}

class FixedVectorUpdatePass final : public MirPass {
public:
    std::string name() const override { return "vectorize-fixed-update"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::map<std::string, std::size_t> localArrayCounts;
            collectLocalArrays(*function.body, localArrayCounts);
            std::set<std::string> localArrays;
            for (const auto& [name, count] : localArrayCounts) {
                if (count == 1) localArrays.insert(name);
            }
            for (const MirDecl& global : module.globals) {
                localArrays.erase(global.name);
            }
            for (const ParameterInfo& parameter : function.params) {
                localArrays.erase(parameter.name);
            }
            changed |= vectorizeStmt(*function.body, localArrays);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(FixedVectorUpdatePass)

}  // namespace mc::mir_detail

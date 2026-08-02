#include "mir_pass_modular_domain.h"

#include <limits>
#include <optional>

namespace mc::mir_detail {
namespace {

struct RecursiveCoverage {
    std::string array;
    std::string offset;
    std::string extent;
};

bool isScalarLoadNamed(const MirExpr& expression, const std::string& name) {
    return expression.kind == MirExprKind::Load && expression.address &&
           expression.address->indices.empty() && expression.address->name == name;
}

bool isIntegerConstant(const MirExpr& expression, std::int64_t value) {
    return isScalarConst(expression) && intValue(expression) == value;
}

std::optional<std::int64_t> constantValue(
    const MirExpr& expression,
    const std::unordered_map<std::string, std::int64_t>& constants) {
    if (isScalarConst(expression)) return intValue(expression);
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->indices.empty()) {
        auto found = constants.find(expression.address->name);
        if (found != constants.end()) return found->second;
    }
    return std::nullopt;
}

MirExprPtr extentHalf(SourceLocation location, const std::string& extent) {
    return makeBinaryExpr(location, "/",
                          makeScalarLoad(location, extent, Type::intType()),
                          makeIntConst(location, 2));
}

MirExprPtr offsetHalf(SourceLocation location, const std::string& offset,
                      const std::string& extent) {
    return makeBinaryExpr(
        location, "+", makeScalarLoad(location, offset, Type::intType()),
        extentHalf(location, extent));
}

bool isAddressValue(const MirExpr& expression, const std::string& name) {
    return expression.kind == MirExprKind::Address && expression.address &&
           expression.address->name == name && expression.address->indices.empty();
}

bool containsReturn(const MirStmt& statement) {
    if (statement.kind == MirStmtKind::Return) return true;
    if (statement.thenStmt && containsReturn(*statement.thenStmt)) return true;
    if (statement.elseStmt && containsReturn(*statement.elseStmt)) return true;
    if (statement.body && containsReturn(*statement.body)) return true;
    for (const MirStmtPtr& child : statement.statements) {
        if (containsReturn(*child)) return true;
    }
    return false;
}

bool hasUnitBaseCase(const MirFunction& function, const std::string& extent) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return false;
    for (const MirStmtPtr& statement : function.body->statements) {
        if (statement->kind != MirStmtKind::If || !statement->condition ||
            !statement->thenStmt || !containsReturn(*statement->thenStmt)) {
            continue;
        }
        const MirExpr& condition = *statement->condition;
        if (condition.kind != MirExprKind::Binary || condition.op != "==" ||
            condition.operands.size() != 2) {
            continue;
        }
        if ((isScalarLoadNamed(*condition.operands[0], extent) &&
             isIntegerConstant(*condition.operands[1], 1)) ||
            (isScalarLoadNamed(*condition.operands[1], extent) &&
             isIntegerConstant(*condition.operands[0], 1))) {
            return true;
        }
    }
    return false;
}

const MirExpr* directCall(const MirStmt& statement,
                          const std::string& callee) {
    if (statement.kind != MirStmtKind::Eval || !statement.expr ||
        statement.expr->kind != MirExprKind::Call ||
        statement.expr->callee != callee) {
        return nullptr;
    }
    return statement.expr.get();
}

bool callMatchesHalf(const MirExpr& call, std::size_t arrayParameter,
                     std::size_t offsetParameter, std::size_t extentParameter,
                     const RecursiveCoverage& coverage, bool upperHalf) {
    if (call.operands.size() <=
        std::max({arrayParameter, offsetParameter, extentParameter})) {
        return false;
    }
    if (!isAddressValue(*call.operands[arrayParameter], coverage.array)) {
        return false;
    }
    MirExprPtr expectedExtent = extentHalf(call.loc, coverage.extent);
    if (!sameVectorExpr(*call.operands[extentParameter], *expectedExtent)) {
        return false;
    }
    MirExprPtr expectedOffset =
        upperHalf ? offsetHalf(call.loc, coverage.offset, coverage.extent)
                  : makeScalarLoad(call.loc, coverage.offset, Type::intType());
    return sameVectorExpr(*call.operands[offsetParameter], *expectedOffset);
}

bool noUnsafeStatementBetween(const MirStmt& statement,
                              const std::string& array) {
    if (statement.kind == MirStmtKind::Store && statement.address &&
        statement.address->name == array && !statement.address->indices.empty()) {
        return false;
    }
    auto addressHasEffects = [](const MirAddress* address) {
        return address &&
               std::any_of(address->indices.begin(), address->indices.end(),
                           [](const MirExprPtr& index) {
                               return exprHasSideEffects(*index);
                           });
    };
    if (addressHasEffects(statement.address.get()) ||
        addressHasEffects(statement.sourceAddress.get()) ||
        addressHasEffects(statement.coefficientAddress.get())) {
        return false;
    }
    if ((statement.expr && exprHasSideEffects(*statement.expr)) ||
        (statement.secondaryExpr &&
         exprHasSideEffects(*statement.secondaryExpr)) ||
        (statement.condition && exprHasSideEffects(*statement.condition)) ||
        (statement.local.init && statement.local.init->expr &&
         exprHasSideEffects(*statement.local.init->expr))) {
        return false;
    }
    if (statement.thenStmt &&
        !noUnsafeStatementBetween(*statement.thenStmt, array)) {
        return false;
    }
    if (statement.elseStmt &&
        !noUnsafeStatementBetween(*statement.elseStmt, array)) {
        return false;
    }
    if (statement.body && !noUnsafeStatementBetween(*statement.body, array)) {
        return false;
    }
    return std::all_of(
        statement.statements.begin(), statement.statements.end(),
        [&](const MirStmtPtr& child) {
            return noUnsafeStatementBetween(*child, array);
        });
}

bool annotateCoveredLoopInStatement(
    MirStmtPtr& statement, const RecursiveCoverage& coverage,
    const std::unordered_map<std::string, std::int64_t>& constants,
    const std::set<std::string>& names, std::size_t nextTemporary) {
    if (!statement) return false;
    if (statement->kind == MirStmtKind::While && statement->body &&
        statement->body->kind == MirStmtKind::Block) {
        std::int64_t modulus = 0;
        bool consistent = true;
        for (const MirStmtPtr& child : statement->body->statements) {
            if (child->kind != MirStmtKind::Store || !child->address ||
                child->address->name != coverage.array ||
                child->address->indices.empty()) {
                continue;
            }
            if (!child->expr || child->expr->kind != MirExprKind::Binary ||
                child->expr->op != "%" || child->expr->operands.size() != 2) {
                consistent = false;
                break;
            }
            std::optional<std::int64_t> value =
                constantValue(*child->expr->operands[1], constants);
            if (!value || *value <= 0 ||
                *value > std::numeric_limits<std::int32_t>::max() ||
                (modulus != 0 && *value != modulus)) {
                consistent = false;
                break;
            }
            modulus = *value;
        }
        if (!consistent || modulus == 0) return false;

        modular_domain::Proof proof{
            "divide_conquer_disjoint_halves", "paired_contiguous_halves",
            "positive_power_of_two_extent", coverage.array, coverage.offset,
            coverage.extent, modulus};
        if (!modular_domain::canReduceLoop(*statement, proof, constants, names,
                                           nextTemporary)) {
            return false;
        }
        modular_domain::attachProof(*statement, proof);
        return true;
    }
    if (statement->kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement->statements) {
            if (annotateCoveredLoopInStatement(child, coverage, constants, names,
                                               nextTemporary)) {
                return true;
            }
            if (!noUnsafeStatementBetween(*child, coverage.array)) return false;
        }
        return false;
    }
    if (statement->kind == MirStmtKind::If) {
        if (!statement->condition || exprHasSideEffects(*statement->condition)) {
            return false;
        }
        if (annotateCoveredLoopInStatement(statement->thenStmt, coverage,
                                           constants, names, nextTemporary)) {
            return true;
        }
        return annotateCoveredLoopInStatement(statement->elseStmt, coverage,
                                              constants, names, nextTemporary);
    }
    return false;
}

bool findCoverageAndAnnotate(
    MirFunction& function,
    const std::unordered_map<std::string, std::int64_t>& constants,
    const std::set<std::string>& names, std::size_t nextTemporary) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return false;
    for (std::size_t arrayParameter = 0;
         arrayParameter < function.params.size(); ++arrayParameter) {
        if (!function.params[arrayParameter].type.isArray()) continue;
        for (std::size_t extentParameter = 0;
             extentParameter < function.params.size(); ++extentParameter) {
            if (extentParameter == arrayParameter ||
                !function.params[extentParameter].type.isScalar()) {
                continue;
            }
            const std::string& extent = function.params[extentParameter].name;
            if (!hasUnitBaseCase(function, extent)) continue;
            for (std::size_t offsetParameter = 0;
                 offsetParameter < function.params.size(); ++offsetParameter) {
                if (offsetParameter == arrayParameter ||
                    offsetParameter == extentParameter ||
                    !function.params[offsetParameter].type.isScalar()) {
                    continue;
                }
                RecursiveCoverage coverage{function.params[arrayParameter].name,
                                           function.params[offsetParameter].name,
                                           extent};
                std::size_t lowerCall = function.body->statements.size();
                std::size_t upperCall = function.body->statements.size();
                for (std::size_t index = 0;
                     index < function.body->statements.size(); ++index) {
                    const MirExpr* call = directCall(
                        *function.body->statements[index], function.name);
                    if (!call) continue;
                    if (callMatchesHalf(*call, arrayParameter, offsetParameter,
                                        extentParameter, coverage, false)) {
                        lowerCall = index;
                    }
                    if (callMatchesHalf(*call, arrayParameter, offsetParameter,
                                        extentParameter, coverage, true)) {
                        upperCall = index;
                    }
                }
                if (lowerCall == function.body->statements.size() ||
                    upperCall == function.body->statements.size()) {
                    continue;
                }
                const std::size_t lastCall = std::max(lowerCall, upperCall);
                for (std::size_t loopIndex = lastCall + 1;
                     loopIndex < function.body->statements.size(); ++loopIndex) {
                    bool safeGap = true;
                    for (std::size_t gap = lastCall + 1; gap < loopIndex; ++gap) {
                        safeGap &= noUnsafeStatementBetween(
                            *function.body->statements[gap], coverage.array);
                    }
                    if (!safeGap) break;
                    if (annotateCoveredLoopInStatement(
                            function.body->statements[loopIndex], coverage,
                            constants, names, nextTemporary)) {
                        function.metadata["modular_domain_producer"] =
                            "divide-conquer-modular-domain";
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool annotateDivideConquerDomains(MirModule& module) {
    const auto constants = modular_domain::collectIntegerConstants(module);
    const auto names = modular_domain::collectModuleNames(module);
    bool changed = false;
    std::size_t nextTemporary = 0;
    for (MirFunction& function : module.functions) {
        changed |= findCoverageAndAnnotate(function, constants, names,
                                           nextTemporary);
    }
    return changed;
}

class DivideConquerModularDomainPass final : public MirPass {
public:
    std::string name() const override {
        return "divide-conquer-modular-domain";
    }

    bool run(MirModule& module) override {
        return annotateDivideConquerDomains(module);
    }
};

// Compatibility entry point for existing command lines.  O1 schedules the
// producer and consumer independently, but explicitly requesting the old pass
// still performs the same complete transformation.
class RecursiveModularRangePass final : public MirPass {
public:
    std::string name() const override { return "recursive-modular-range"; }

    bool run(MirModule& module) override {
        const bool produced = annotateDivideConquerDomains(module);
        const auto constants = modular_domain::collectIntegerConstants(module);
        auto names = modular_domain::collectModuleNames(module);
        std::size_t nextTemporary = 0;
        const bool reduced = modular_domain::reduceAttachedDomains(
            module, constants, names, nextTemporary);
        return produced || reduced;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(DivideConquerModularDomainPass)
MC_DEFINE_MIR_PASS_FACTORY(RecursiveModularRangePass)

}  // namespace mc::mir_detail

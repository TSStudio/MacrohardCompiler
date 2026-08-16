#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail::recurrence_detail {

namespace {

bool extractModularAccumulation(const MirStmt* stmt,
                                const std::string& result,
                                std::string& multiplicand,
                                std::string& modulus) {
    std::vector<StatementRef> statements =
        stmt ? semanticStatements(*stmt) : std::vector<StatementRef>{};
    if (statements.size() != 1) return false;
    std::string target;
    const MirExpr* assigned =
        assignedScalarExpr(*statements.front().stmt, target);
    if (!assigned || target != result || assigned->kind != MirExprKind::Binary ||
        assigned->op != "%" || assigned->operands.size() != 2) {
        return false;
    }
    const MirExpr* sum = assigned->operands[0].get();
    const std::string* mod = scalarLoadName(assigned->operands[1].get());
    if (!sum || !mod || sum->kind != MirExprKind::Binary || sum->op != "+" ||
        sum->operands.size() != 2) {
        return false;
    }
    const std::string* lhs = scalarLoadName(sum->operands[0].get());
    const std::string* rhs = scalarLoadName(sum->operands[1].get());
    if (!lhs || !rhs) return false;
    if (*lhs == result && *rhs != result) {
        multiplicand = *rhs;
    } else if (*rhs == result && *lhs != result) {
        multiplicand = *lhs;
    } else {
        return false;
    }
    modulus = *mod;
    return true;
}

}  // namespace

bool proveIterativeModularMultiply(const MirFunction& function,
                                   ArithmeticRecurrenceProof& proof) {
    std::vector<StatementRef> statements =
        semanticStatements(*function.body);
    std::set<std::string> parameters;
    for (const ParameterInfo& parameter : function.params) {
        parameters.insert(parameter.name);
    }
    std::unordered_map<std::string, std::size_t> declarations;
    if (!collectIntegerLocals(statements, parameters, declarations)) {
        return false;
    }

    const MirStmt* loop = nullptr;
    std::size_t loopOrder = 0;
    const MirStmt* returnStmt = nullptr;
    std::size_t returnOrder = 0;
    for (const StatementRef& item : statements) {
        if (item.stmt->kind == MirStmtKind::While) {
            if (loop) return false;
            loop = item.stmt;
            loopOrder = item.order;
        } else if (item.stmt->kind == MirStmtKind::Return) {
            if (returnStmt) return false;
            returnStmt = item.stmt;
            returnOrder = item.order;
        }
    }
    if (!loop || !loop->body || !returnStmt || loopOrder >= returnOrder) {
        return false;
    }
    const std::string* returned = scalarLoadName(returnStmt->expr.get());
    if (!returned || declarations.count(*returned) == 0) return false;
    std::string result = *returned;

    const MirStmt* resultInitialization = nullptr;
    for (const StatementRef& item : statements) {
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
        if (target == result && isIntegerConstant(assigned, 0) &&
            item.order < loopOrder) {
            if (resultInitialization) return false;
            resultInitialization = item.stmt;
        }
    }
    if (!resultInitialization) return false;

    std::string multiplier;
    for (const ParameterInfo& parameter : function.params) {
        if (parameter.type.isScalar() &&
            parameter.type.scalar == ScalarKind::Int &&
            matchNonzeroTest(loop->condition.get(), parameter.name)) {
            if (!multiplier.empty()) return false;
            multiplier = parameter.name;
        }
    }
    if (multiplier.empty()) return false;

    std::vector<StatementRef> body = semanticStatements(*loop->body);
    const MirStmt* oddUpdate = nullptr;
    std::size_t oddOrder = 0;
    std::string multiplicand;
    std::string modulus;
    for (const StatementRef& item : body) {
        const MirStmt& stmt = *item.stmt;
        if (stmt.kind != MirStmtKind::If) continue;
        bool trueMeansOdd = false;
        if (!classifyOddTest(stmt.condition.get(), multiplier, trueMeansOdd)) {
            continue;
        }
        const MirStmt* oddBranch =
            trueMeansOdd ? stmt.thenStmt.get() : stmt.elseStmt.get();
        const MirStmt* otherBranch =
            trueMeansOdd ? stmt.elseStmt.get() : stmt.thenStmt.get();
        std::string candidateMultiplicand;
        std::string candidateModulus;
        if (!isSemanticallyEmpty(otherBranch) ||
            !extractModularAccumulation(oddBranch, result,
                                        candidateMultiplicand,
                                        candidateModulus)) {
            continue;
        }
        if (oddUpdate) return false;
        oddUpdate = &stmt;
        oddOrder = item.order;
        multiplicand = candidateMultiplicand;
        modulus = candidateModulus;
    }
    if (!oddUpdate) return false;

    const MirStmt* doubled = nullptr;
    std::size_t doubledOrder = 0;
    const MirStmt* shifted = nullptr;
    std::size_t shiftedOrder = 0;
    for (const StatementRef& item : body) {
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
        if (target == multiplicand && assigned &&
            assigned->kind == MirExprKind::Binary && assigned->op == "%" &&
            assigned->operands.size() == 2 &&
            matchDoubleExpr(assigned->operands[0].get(), multiplicand)) {
            const std::string* mod = scalarLoadName(assigned->operands[1].get());
            if (!mod || *mod != modulus || doubled) return false;
            doubled = item.stmt;
            doubledOrder = item.order;
        } else if (target == multiplier &&
                   matchHalfExpr(assigned, multiplier)) {
            if (shifted) return false;
            shifted = item.stmt;
            shiftedOrder = item.order;
        }
    }
    if (!doubled || !shifted || oddOrder >= doubledOrder ||
        oddOrder >= shiftedOrder) {
        return false;
    }

    std::size_t multiplicandIndex = parameterIndex(function, multiplicand);
    std::size_t multiplierIndex = parameterIndex(function, multiplier);
    std::set<std::string> roles = {result, multiplicand, multiplier, modulus};
    if (multiplicandIndex == function.params.size() ||
        multiplierIndex == function.params.size() || roles.size() != 4 ||
        declarations.count(modulus) != 0) {
        return false;
    }

    std::set<const MirStmt*> bodyRecognized = {oddUpdate, doubled, shifted};
    for (const StatementRef& item : body) {
        if (bodyRecognized.count(item.stmt) == 0) return false;
    }
    std::set<const MirStmt*> topRecognized = {
        resultInitialization, loop, returnStmt};
    for (const StatementRef& item : statements) {
        if (topRecognized.count(item.stmt) != 0 ||
            isUninitializedLocal(*item.stmt)) {
            continue;
        }
        return false;
    }

    proof.kind = ArithmeticRecurrenceKind::ModularMultiplyIterative;
    proof.anchor = loop;
    proof.stateRoles = {{"accumulator", result},
                        {"multiplicand", multiplicand},
                        {"multiplier", multiplier},
                        {"modulus", modulus}};
    proof.parameterRoles = {{"multiplicand", multiplicandIndex},
                            {"multiplier", multiplierIndex}};
    proof.facts["doubles_multiplicand"] = "true";
    proof.transition =
        "odd adds multiplicand to accumulator; multiplicand "
        "doubles; multiplier halves";
    proof.measure = "nonnegative multiplier strictly decreases by halving";
    proof.invariant =
        "accumulator plus remaining binary product is preserved "
        "modulo modulus";
    proof.effectBoundary = "closed scalar loop; no unrecognized statements";
    proof.guardPolicy = "runtime nonnegative and signed-overflow guard";
    proof.proofKind = "binary_iterative_state_transition";
    return true;
}

}  // namespace mc::mir_detail::recurrence_detail

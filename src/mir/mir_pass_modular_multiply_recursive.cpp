#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail::recurrence_detail {

namespace {

bool matchZeroBaseCase(const MirStmt& stmt, const std::string& multiplier) {
    return stmt.kind == MirStmtKind::If &&
           isSemanticallyEmpty(stmt.elseStmt.get()) &&
           matchCommutativeLoadConstBinary(stmt.condition.get(), "==",
                                           multiplier, 0) &&
           isIntegerConstant(returnedExpr(stmt.thenStmt.get()), 0);
}

bool matchOneBaseCase(const MirStmt& stmt, const std::string& multiplier,
                      const std::string& multiplicand,
                      const std::string& modulus) {
    if (stmt.kind != MirStmtKind::If ||
        !isSemanticallyEmpty(stmt.elseStmt.get()) ||
        !matchCommutativeLoadConstBinary(stmt.condition.get(), "==", multiplier,
                                         1)) {
        return false;
    }
    const MirExpr* returned = returnedExpr(stmt.thenStmt.get());
    if (!returned || returned->kind != MirExprKind::Binary ||
        returned->op != "%" || returned->operands.size() != 2) {
        return false;
    }
    const std::string* value = scalarLoadName(returned->operands[0].get());
    const std::string* mod = scalarLoadName(returned->operands[1].get());
    return value && mod && *value == multiplicand && *mod == modulus;
}

bool extractModularAddReturn(const MirStmt* stmt, const std::string& current,
                             std::string& multiplicand,
                             std::string& modulus) {
    const MirExpr* returned = returnedExpr(stmt);
    if (!returned || returned->kind != MirExprKind::Binary ||
        returned->op != "%" || returned->operands.size() != 2) {
        return false;
    }
    const MirExpr* sum = returned->operands[0].get();
    const std::string* mod = scalarLoadName(returned->operands[1].get());
    if (!sum || !mod || sum->kind != MirExprKind::Binary || sum->op != "+" ||
        sum->operands.size() != 2) {
        return false;
    }
    const std::string* lhs = scalarLoadName(sum->operands[0].get());
    const std::string* rhs = scalarLoadName(sum->operands[1].get());
    if (!lhs || !rhs) return false;
    if (*lhs == current && *rhs != current) {
        multiplicand = *rhs;
    } else if (*rhs == current && *lhs != current) {
        multiplicand = *lhs;
    } else {
        return false;
    }
    modulus = *mod;
    return true;
}

bool negativeRemainderSkipsOddBranch(const MirExpr* condition,
                                     const std::string& multiplier) {
    if (!condition || condition->kind != MirExprKind::Binary ||
        condition->op != "==" || condition->operands.size() != 2) {
        return false;
    }
    const MirExpr* remainder = nullptr;
    const MirExpr* one = nullptr;
    for (int side = 0; side < 2; ++side) {
        if (condition->operands[side]->kind == MirExprKind::Binary) {
            remainder = condition->operands[side].get();
            one = condition->operands[1 - side].get();
        }
    }
    return remainder && one && isIntegerConstant(one, 1) &&
           matchLoadConstBinary(remainder, "%", multiplier, 2);
}

bool matchSelfRecursiveCall(
    const MirFunction& function, const std::vector<StatementRef>& statements,
    const std::unordered_map<std::string, std::size_t>& declarations,
    const std::string& multiplier, StatementRef& recursive,
    const MirStmt*& quotientDefinition, std::string& current) {
    std::size_t multiplierIndex = parameterIndex(function, multiplier);
    bool found = false;
    for (const StatementRef& item : statements) {
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
        if (!assigned || assigned->kind != MirExprKind::Call ||
            assigned->callee != function.name ||
            assigned->operands.size() != function.params.size() ||
            declarations.count(target) == 0) {
            continue;
        }
        bool argumentsMatch = true;
        const MirStmt* candidateQuotient = nullptr;
        for (std::size_t index = 0; index < function.params.size(); ++index) {
            const MirExpr* argument = assigned->operands[index].get();
            if (index != multiplierIndex) {
                const std::string* loaded = scalarLoadName(argument);
                argumentsMatch &=
                    loaded && *loaded == function.params[index].name;
                continue;
            }
            if (matchHalfExpr(argument, multiplier)) continue;
            const std::string* temporary = scalarLoadName(argument);
            if (!temporary || declarations.count(*temporary) == 0) {
                argumentsMatch = false;
                continue;
            }
            const MirStmt* uniqueDefinition = nullptr;
            for (const StatementRef& definition : statements) {
                if (definition.order >= item.order) break;
                std::string definitionTarget;
                const MirExpr* definitionExpr =
                    assignedScalarExpr(*definition.stmt, definitionTarget);
                if (definitionTarget == *temporary &&
                    matchHalfExpr(definitionExpr, multiplier)) {
                    if (uniqueDefinition) {
                        uniqueDefinition = nullptr;
                        argumentsMatch = false;
                        break;
                    }
                    uniqueDefinition = definition.stmt;
                }
            }
            if (!uniqueDefinition) {
                argumentsMatch = false;
            } else {
                candidateQuotient = uniqueDefinition;
            }
        }
        if (!argumentsMatch || found) return false;
        found = true;
        recursive = item;
        quotientDefinition = candidateQuotient;
        current = target;
    }
    return found;
}

bool proveForMultiplier(
    const MirFunction& function, const std::vector<StatementRef>& statements,
    const std::unordered_map<std::string, std::size_t>& declarations,
    const std::string& multiplier, ArithmeticRecurrenceProof& proof) {
    const MirStmt* zeroCase = nullptr;
    std::size_t zeroOrder = 0;
    for (const StatementRef& item : statements) {
        if (!matchZeroBaseCase(*item.stmt, multiplier)) continue;
        if (zeroCase) return false;
        zeroCase = item.stmt;
        zeroOrder = item.order;
    }
    if (!zeroCase) return false;

    StatementRef recursive;
    const MirStmt* quotientDefinition = nullptr;
    std::string current;
    if (!matchSelfRecursiveCall(function, statements, declarations, multiplier,
                                recursive, quotientDefinition, current) ||
        zeroOrder >= recursive.order) {
        return false;
    }

    const MirStmt* doubled = nullptr;
    std::size_t doubledOrder = 0;
    std::string modulus;
    for (const StatementRef& item : statements) {
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
        if (target != current || !assigned ||
            assigned->kind != MirExprKind::Binary || assigned->op != "%" ||
            assigned->operands.size() != 2 ||
            !matchDoubleExpr(assigned->operands[0].get(), current)) {
            continue;
        }
        const std::string* mod = scalarLoadName(assigned->operands[1].get());
        if (!mod || doubled) return false;
        doubled = item.stmt;
        doubledOrder = item.order;
        modulus = *mod;
    }
    if (!doubled || recursive.order >= doubledOrder) return false;

    const MirStmt* oddCase = nullptr;
    std::size_t oddOrder = 0;
    std::string multiplicand;
    for (const StatementRef& item : statements) {
        const MirStmt& stmt = *item.stmt;
        if (stmt.kind != MirStmtKind::If || !stmt.thenStmt ||
            !stmt.elseStmt) {
            continue;
        }
        bool trueMeansOdd = false;
        if (!classifyOddTest(stmt.condition.get(), multiplier, trueMeansOdd)) {
            continue;
        }
        const MirStmt* oddBranch =
            trueMeansOdd ? stmt.thenStmt.get() : stmt.elseStmt.get();
        const MirStmt* evenBranch =
            trueMeansOdd ? stmt.elseStmt.get() : stmt.thenStmt.get();
        const std::string* evenValue = scalarLoadName(returnedExpr(evenBranch));
        std::string candidateMultiplicand;
        std::string candidateModulus;
        if (!evenValue || *evenValue != current ||
            !extractModularAddReturn(oddBranch, current, candidateMultiplicand,
                                     candidateModulus) ||
            candidateModulus != modulus) {
            continue;
        }
        if (oddCase) return false;
        oddCase = &stmt;
        oddOrder = item.order;
        multiplicand = candidateMultiplicand;
    }
    if (!oddCase || doubledOrder >= oddOrder) return false;

    std::size_t multiplicandIndex = parameterIndex(function, multiplicand);
    std::size_t multiplierIndex = parameterIndex(function, multiplier);
    std::set<std::string> roles = {multiplicand, multiplier, modulus, current};
    if (multiplicandIndex == function.params.size() ||
        multiplierIndex == function.params.size() || roles.size() != 4 ||
        declarations.count(modulus) != 0) {
        return false;
    }

    const MirStmt* oneCase = nullptr;
    std::size_t oneOrder = 0;
    for (const StatementRef& item : statements) {
        if (!matchOneBaseCase(*item.stmt, multiplier, multiplicand, modulus)) {
            continue;
        }
        if (oneCase) return false;
        oneCase = item.stmt;
        oneOrder = item.order;
    }
    if (oneCase && oneOrder >= recursive.order) return false;

    std::set<const MirStmt*> recognized = {zeroCase, recursive.stmt, doubled,
                                           oddCase};
    if (oneCase) recognized.insert(oneCase);
    if (quotientDefinition) recognized.insert(quotientDefinition);
    for (const StatementRef& item : statements) {
        if (recognized.count(item.stmt) != 0 ||
            isUninitializedLocal(*item.stmt)) {
            continue;
        }
        return false;
    }

    proof.kind = ArithmeticRecurrenceKind::ModularMultiplyRecursive;
    proof.anchor = function.body.get();
    proof.stateRoles = {{"multiplicand", multiplicand},
                        {"multiplier", multiplier},
                        {"modulus", modulus},
                        {"partial_result", current}};
    proof.parameterRoles = {{"multiplicand", multiplicandIndex},
                            {"multiplier", multiplierIndex}};
    proof.facts["doubles_multiplicand"] = "false";
    proof.facts["negative_multiplier_returns_zero"] =
        negativeRemainderSkipsOddBranch(oddCase->condition.get(), multiplier)
            ? "true"
            : "false";
    proof.transition =
        "q=floor(multiplier/2); partial=2*recur(q); "
        "odd adds multiplicand; every result reduced by modulus";
    proof.measure = "nonnegative multiplier strictly decreases by halving";
    proof.invariant = "return equals repeated modular addition of multiplicand";
    proof.effectBoundary = "closed scalar recursion; no unrecognized statements";
    proof.guardPolicy = "runtime nonnegative and signed-overflow guard";
    proof.proofKind = "binary_recursive_state_transition";
    return true;
}

}  // namespace

bool proveRecursiveModularMultiply(const MirFunction& function,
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
    bool found = false;
    for (const ParameterInfo& parameter : function.params) {
        if (!parameter.type.isScalar() ||
            parameter.type.scalar != ScalarKind::Int) {
            continue;
        }
        ArithmeticRecurrenceProof candidate;
        if (!proveForMultiplier(function, statements, declarations,
                                parameter.name, candidate)) {
            continue;
        }
        if (found) return false;
        found = true;
        proof = std::move(candidate);
    }
    return found;
}

}  // namespace mc::mir_detail::recurrence_detail

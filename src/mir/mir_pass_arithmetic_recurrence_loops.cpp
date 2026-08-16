#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail::recurrence_detail {

namespace {

using Prefix = std::vector<const MirStmt*>;

bool findInductionUpdate(const std::vector<StatementRef>& body,
                         const MirExpr* condition, const MirStmt*& update,
                         std::string& induction, std::string& step);

bool isClosedLoop(const MirStmt& loop) {
    if (loop.kind != MirStmtKind::While || !loop.body ||
        stmtHasCall(*loop.body) || stmtHasBreakOrContinue(*loop.body)) {
        return false;
    }
    std::vector<StatementRef> statements = semanticStatements(*loop.body);
    return std::none_of(statements.begin(), statements.end(),
                        [](const StatementRef& item) {
                            return item.stmt->kind == MirStmtKind::While ||
                                   item.stmt->kind == MirStmtKind::Return;
                        });
}

bool allRecognized(const std::vector<StatementRef>& statements,
                   const std::set<const MirStmt*>& recognized) {
    for (const StatementRef& item : statements) {
        if (recognized.count(item.stmt) == 0 &&
            !isUninitializedLocal(*item.stmt)) {
            return false;
        }
    }
    return true;
}

const MirExpr* latestScalarDefinition(const Prefix& prefix,
                                      const std::string& name) {
    const MirExpr* result = nullptr;
    for (const MirStmt* stmt : prefix) {
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*stmt, target);
        if (assigned && target == name) {
            result = assigned;
            continue;
        }
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*stmt, reads, writes);
        if (writes.count(name) != 0 || stmtHasCall(*stmt)) result = nullptr;
    }
    return result;
}

bool scalarKnownZeroAtEnd(const Prefix& prefix, const std::string& name) {
    bool knownZero = false;
    for (const MirStmt* stmt : prefix) {
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*stmt, target);
        if (assigned && target == name) {
            knownZero = isIntegerConstant(assigned, 0);
            continue;
        }
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*stmt, reads, writes);
        if (writes.count(name) != 0 || stmtHasCall(*stmt)) knownZero = false;
    }
    return knownZero;
}

bool matchScalarCopy(const MirExpr* expr, const std::string& source) {
    const std::string* loaded = scalarLoadName(expr);
    return loaded && *loaded == source;
}

bool extractModuloProduct(const MirExpr* expr, const std::string& lhs,
                          const std::string& rhs, std::string& modulus) {
    if (!expr || expr->kind != MirExprKind::Binary || expr->op != "%" ||
        expr->operands.size() != 2) {
        return false;
    }
    const MirExpr* product = expr->operands[0].get();
    const std::string* mod = scalarLoadName(expr->operands[1].get());
    if (!mod || !product || product->kind != MirExprKind::Binary ||
        product->op != "*" || product->operands.size() != 2) {
        return false;
    }
    const std::string* left = scalarLoadName(product->operands[0].get());
    const std::string* right = scalarLoadName(product->operands[1].get());
    if (!left || !right ||
        !((*left == lhs && *right == rhs) ||
          (*left == rhs && *right == lhs))) {
        return false;
    }
    modulus = *mod;
    return true;
}

int positivePowerOfTwoShift(const MirExpr* expr) {
    if (!expr || !isScalarConst(*expr)) return -1;
    std::int64_t value = intValue(*expr);
    if (value <= 1 || (value & (value - 1)) != 0) return -1;
    int shift = 0;
    while (value > 1) {
        value >>= 1;
        ++shift;
    }
    return shift;
}

const MirExpr* strictIncreasingBound(const MirExpr* condition,
                                     const std::string& induction) {
    if (!condition || condition->kind != MirExprKind::Binary ||
        condition->operands.size() != 2) {
        return nullptr;
    }
    if (condition->op == "<" &&
        scalarLoadName(condition->operands[0].get()) &&
        *scalarLoadName(condition->operands[0].get()) == induction) {
        return condition->operands[1].get();
    }
    if (condition->op == ">" &&
        scalarLoadName(condition->operands[1].get()) &&
        *scalarLoadName(condition->operands[1].get()) == induction) {
        return condition->operands[0].get();
    }
    return nullptr;
}

bool provePowerOfTwoDivisionImpl(const MirStmt& loop, const Prefix& prefix,
                                 ArithmeticRecurrenceProof& proof) {
    if (!isClosedLoop(loop) || !loop.condition) return false;
    std::vector<StatementRef> body = semanticStatements(*loop.body);
    const MirStmt* inductionUpdate = nullptr;
    std::string induction;
    std::string step;
    if (!findInductionUpdate(body, loop.condition.get(), inductionUpdate,
                             induction, step) ||
        step != "1" || !scalarKnownZeroAtEnd(prefix, induction)) {
        return false;
    }

    const MirExpr* bound =
        strictIncreasingBound(loop.condition.get(), induction);
    if (!bound || bound->type.scalar != ScalarKind::Int ||
        !bound->type.isScalar() || exprHasSideEffects(*bound) ||
        exprReadsName(bound, induction)) {
        return false;
    }

    const MirStmt* divisionUpdate = nullptr;
    std::string state;
    int shift = -1;
    std::set<std::string> localNames;
    for (const StatementRef& item : body) {
        if (item.stmt->kind == MirStmtKind::Local) {
            localNames.insert(item.stmt->local.name);
        }
        if (item.stmt == inductionUpdate) continue;
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
        if (!assigned || assigned->kind != MirExprKind::Binary ||
            assigned->op != "/" || assigned->operands.size() != 2 ||
            !scalarLoadName(assigned->operands[0].get()) ||
            *scalarLoadName(assigned->operands[0].get()) != target) {
            continue;
        }
        const MirExpr* divisor = assigned->operands[1].get();
        int candidateShift = positivePowerOfTwoShift(divisor);
        if (target.empty() || target == induction || candidateShift < 1 ||
            divisionUpdate || assigned->type.scalar != ScalarKind::Int ||
            !assigned->type.isScalar() || divisor->type.scalar != ScalarKind::Int ||
            !divisor->type.isScalar()) {
            return false;
        }
        divisionUpdate = item.stmt;
        state = target;
        shift = candidateShift;
    }
    if (!divisionUpdate ||
        localNames.count(induction) != 0 || localNames.count(state) != 0 ||
        !allRecognized(body, {divisionUpdate, inductionUpdate})) {
        return false;
    }

    std::set<std::string> boundReads;
    std::set<std::string> loopReads;
    std::set<std::string> loopWrites;
    collectExprReads(*bound, boundReads);
    collectStmtReadsWrites(*loop.body, loopReads, loopWrites);
    for (const std::string& read : boundReads) {
        if (loopWrites.count(read) != 0) return false;
    }
    if (boundReads.count(state) != 0) return false;

    proof.kind = ArithmeticRecurrenceKind::PowerOfTwoDivision;
    proof.anchor = &loop;
    proof.stateRoles = {{"value", state}, {"induction", induction}};
    proof.expressionRoles = {{"iteration_bound", bound}};
    proof.facts["divisor"] = std::to_string(1U << shift);
    proof.facts["shift"] = std::to_string(shift);
    proof.facts["initial_induction"] = "0";
    proof.transition =
        "value becomes trunc(value/2^shift) and induction advances by one";
    proof.measure = "strict unit induction from zero to an invariant bound";
    proof.invariant =
        "k transitions equal trunc(initial_value/2^(shift*k))";
    proof.effectBoundary =
        "one scalar state, one induction, and a readonly iteration bound";
    proof.guardPolicy =
        "positive divisor, exact transition, no calls or escaping control";
    proof.proofKind = "closed_signed_power_of_two_division_recurrence";
    return true;
}

bool proveGcd(const MirStmt& loop, ArithmeticRecurrenceProof& proof) {
    if (!isClosedLoop(loop)) return false;
    std::vector<StatementRef> body = semanticStatements(*loop.body);
    std::set<std::string> localNames;
    for (const StatementRef& item : body) {
        if (item.stmt->kind == MirStmtKind::Local) {
            localNames.insert(item.stmt->local.name);
        }
    }
    for (const StatementRef& remainder : body) {
        std::string remainderTarget;
        const MirExpr* expr = assignedScalarExpr(*remainder.stmt, remainderTarget);
        if (!expr || expr->kind != MirExprKind::Binary || expr->op != "%" ||
            expr->operands.size() != 2) {
            continue;
        }
        const std::string* dividend = scalarLoadName(expr->operands[0].get());
        const std::string* divisor = scalarLoadName(expr->operands[1].get());
        if (!dividend || !divisor || *dividend == *divisor ||
            !matchNonzeroTest(loop.condition.get(), *divisor)) {
            continue;
        }

        const MirStmt* copyOne = nullptr;
        const MirStmt* copyTwo = nullptr;
        if (remainderTarget == *divisor) {
            for (const StatementRef& item : body) {
                std::string target;
                const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
                if (item.order < remainder.order && target != *dividend &&
                    target != *divisor && matchScalarCopy(assigned, *divisor)) {
                    copyOne = item.stmt;
                    for (const StatementRef& final : body) {
                        std::string finalTarget;
                        const MirExpr* finalExpr =
                            assignedScalarExpr(*final.stmt, finalTarget);
                        if (final.order > remainder.order &&
                            finalTarget == *dividend &&
                            matchScalarCopy(finalExpr, target)) {
                            copyTwo = final.stmt;
                        }
                    }
                }
            }
        } else {
            for (const StatementRef& first : body) {
                std::string firstTarget;
                const MirExpr* firstExpr =
                    assignedScalarExpr(*first.stmt, firstTarget);
                if (first.order > remainder.order && firstTarget == *dividend &&
                    matchScalarCopy(firstExpr, *divisor)) {
                    copyOne = first.stmt;
                    for (const StatementRef& second : body) {
                        std::string secondTarget;
                        const MirExpr* secondExpr =
                            assignedScalarExpr(*second.stmt, secondTarget);
                        if (second.order > first.order && secondTarget == *divisor &&
                            matchScalarCopy(secondExpr, remainderTarget)) {
                            copyTwo = second.stmt;
                        }
                    }
                }
            }
        }
        if (!copyOne || !copyTwo) continue;
        std::string temporary = remainderTarget;
        if (remainderTarget == *divisor) {
            std::string target;
            (void)assignedScalarExpr(*copyOne, target);
            temporary = target;
        }
        if (temporary == *dividend || temporary == *divisor ||
            localNames.count(temporary) == 0 ||
            !allRecognized(body, {remainder.stmt, copyOne, copyTwo})) {
            continue;
        }

        proof.kind = ArithmeticRecurrenceKind::GcdReduction;
        proof.anchor = &loop;
        proof.stateRoles = {{"dividend", *dividend}, {"divisor", *divisor}};
        proof.transition = "(a,b) becomes (b,a%b)";
        proof.measure = "absolute divisor decreases under defined remainder";
        proof.invariant = "the set of common divisors is preserved";
        proof.effectBoundary = "two scalar states and one private temporary";
        proof.guardPolicy = "source loop guard proves divisor is nonzero";
        proof.proofKind = "euclidean_remainder_state_transition";
        return true;
    }
    return false;
}

bool extractOddUpdate(const MirStmt& stmt, const std::string& exponent,
                      std::string& result, std::string& base,
                      std::string& modulus) {
    if (stmt.kind != MirStmtKind::If) return false;
    bool trueMeansOdd = false;
    if (!classifyOddTest(stmt.condition.get(), exponent, trueMeansOdd)) {
        return false;
    }
    const MirStmt* update =
        trueMeansOdd ? stmt.thenStmt.get() : stmt.elseStmt.get();
    const MirStmt* empty =
        trueMeansOdd ? stmt.elseStmt.get() : stmt.thenStmt.get();
    if (!isSemanticallyEmpty(empty) || !update) return false;
    std::vector<StatementRef> statements = semanticStatements(*update);
    if (statements.size() != 1) return false;
    std::string target;
    const MirExpr* assigned =
        assignedScalarExpr(*statements.front().stmt, target);
    if (target.empty()) return false;
    const MirExpr* reduced = assigned;
    if (!reduced || reduced->kind != MirExprKind::Binary ||
        reduced->op != "%" || reduced->operands.size() != 2) {
        return false;
    }
    const MirExpr* product = reduced->operands[0].get();
    const std::string* mod = scalarLoadName(reduced->operands[1].get());
    if (!product || !mod || product->kind != MirExprKind::Binary ||
        product->op != "*" || product->operands.size() != 2) {
        return false;
    }
    const std::string* lhs = scalarLoadName(product->operands[0].get());
    const std::string* rhs = scalarLoadName(product->operands[1].get());
    if (!lhs || !rhs) return false;
    if (*lhs == target && *rhs != target) {
        base = *rhs;
    } else if (*rhs == target && *lhs != target) {
        base = *lhs;
    } else {
        return false;
    }
    result = target;
    modulus = *mod;
    return true;
}

bool provePowmod(const MirStmt& loop, const Prefix& prefix,
                 ArithmeticRecurrenceProof& proof) {
    if (!isClosedLoop(loop)) return false;
    std::vector<StatementRef> body = semanticStatements(*loop.body);
    for (const StatementRef& halving : body) {
        std::string exponent;
        const MirExpr* half = assignedScalarExpr(*halving.stmt, exponent);
        if (exponent.empty() || !matchHalfExpr(half, exponent) ||
            !matchNonzeroTest(loop.condition.get(), exponent)) {
            continue;
        }
        for (const StatementRef& conditional : body) {
            std::string result;
            std::string base;
            std::string modulus;
            if (!extractOddUpdate(*conditional.stmt, exponent, result, base,
                                  modulus)) {
                continue;
            }
            const MirStmt* squaring = nullptr;
            std::size_t squaringOrder = 0;
            for (const StatementRef& item : body) {
                std::string target;
                const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
                std::string squareModulus;
                if (target == base &&
                    extractModuloProduct(assigned, base, base, squareModulus) &&
                    squareModulus == modulus) {
                    if (squaring) {
                        squaring = nullptr;
                        break;
                    }
                    squaring = item.stmt;
                    squaringOrder = item.order;
                }
            }
            if (!squaring || result == base || result == exponent ||
                base == exponent || conditional.order >= squaringOrder ||
                conditional.order >= halving.order ||
                !isIntegerConstant(latestScalarDefinition(prefix, result), 1) ||
                !allRecognized(body,
                               {halving.stmt, conditional.stmt, squaring})) {
                continue;
            }

            proof.kind = ArithmeticRecurrenceKind::ModularExponentiation;
            proof.anchor = &loop;
            proof.stateRoles = {{"accumulator", result},
                                {"base", base},
                                {"exponent", exponent},
                                {"modulus", modulus}};
            proof.transition =
                "odd exponent multiplies accumulator by base; base "
                "squares; exponent halves";
            proof.measure =
                "bit length decreases by halving on the nonnegative domain";
            proof.invariant =
                "accumulator times base^exponent represents the "
                "remaining modular power";
            proof.effectBoundary = "closed scalar loop with identity accumulator";
            proof.guardPolicy =
                "transforming consumers must prove a nonnegative exponent and "
                "preserve source overflow semantics";
            proof.proofKind = "binary_exponentiation_state_transition";
            return true;
        }
    }
    return false;
}

bool findInductionUpdate(const std::vector<StatementRef>& body,
                         const MirExpr* condition, const MirStmt*& update,
                         std::string& induction, std::string& step) {
    for (const StatementRef& item : body) {
        std::string target;
        const MirExpr* assigned = assignedScalarExpr(*item.stmt, target);
        std::string candidateStep;
        if (target.empty() || !exprReadsName(condition, target) ||
            !matchStepExpr(assigned, target, candidateStep)) {
            continue;
        }
        if (update) return false;
        update = item.stmt;
        induction = target;
        step = candidateStep;
    }
    return update != nullptr;
}

bool extractAccumulatorOperand(const MirExpr* expr, const std::string& op,
                               const std::string& accumulator,
                               const MirExpr*& contribution) {
    if (!expr || expr->kind != MirExprKind::Binary || expr->op != op ||
        expr->operands.size() != 2) {
        return false;
    }
    for (int side = 0; side < 2; ++side) {
        const std::string* loaded = scalarLoadName(expr->operands[side].get());
        const MirExpr* other = expr->operands[1 - side].get();
        if (loaded && *loaded == accumulator &&
            !exprReadsName(other, accumulator)) {
            contribution = other;
            return true;
        }
    }
    return false;
}

bool extractPolynomialUpdate(const MirExpr* expr,
                             const std::string& accumulator,
                             const MirExpr*& base,
                             const MirExpr*& contribution,
                             const MirExpr*& modulus) {
    const MirExpr* sum = expr;
    modulus = nullptr;
    if (sum && sum->kind == MirExprKind::Binary && sum->op == "%" &&
        sum->operands.size() == 2) {
        modulus = sum->operands[1].get();
        sum = sum->operands[0].get();
    }
    if (!sum || sum->kind != MirExprKind::Binary || sum->op != "+" ||
        sum->operands.size() != 2) {
        return false;
    }
    for (int side = 0; side < 2; ++side) {
        const MirExpr* product = sum->operands[side].get();
        const MirExpr* candidateContribution = sum->operands[1 - side].get();
        if (!product || product->kind != MirExprKind::Binary ||
            product->op != "*" || product->operands.size() != 2 ||
            exprReadsName(candidateContribution, accumulator)) {
            continue;
        }
        for (int factor = 0; factor < 2; ++factor) {
            const std::string* loaded =
                scalarLoadName(product->operands[factor].get());
            const MirExpr* candidateBase = product->operands[1 - factor].get();
            if (loaded && *loaded == accumulator &&
                !exprReadsName(candidateBase, accumulator)) {
                base = candidateBase;
                contribution = candidateContribution;
                return true;
            }
        }
    }
    return false;
}

bool proveLinearReduction(const MirStmt& loop, const Prefix& prefix,
                          ArithmeticRecurrenceProof& proof) {
    if (!isClosedLoop(loop)) return false;
    std::vector<StatementRef> body = semanticStatements(*loop.body);
    std::set<std::string> localNames;
    for (const StatementRef& item : body) {
        if (item.stmt->kind == MirStmtKind::Local) {
            localNames.insert(item.stmt->local.name);
        }
    }
    const MirStmt* inductionUpdate = nullptr;
    std::string induction;
    std::string step;
    if (!findInductionUpdate(body, loop.condition.get(), inductionUpdate,
                             induction, step) ||
        localNames.count(induction) != 0) {
        return false;
    }
    const MirExpr* initialInduction = latestScalarDefinition(prefix, induction);
    std::string inductionTarget;
    const MirExpr* inductionExpr =
        assignedScalarExpr(*inductionUpdate, inductionTarget);
    const MirExpr* stepValue = nullptr;
    bool negateStepValue = false;
    if (inductionExpr && inductionExpr->kind == MirExprKind::Binary &&
        inductionExpr->operands.size() == 2) {
        if (inductionExpr->op == "+") {
            if (isLoadOf(inductionExpr->operands[0].get(), induction)) {
                stepValue = inductionExpr->operands[1].get();
            } else if (isLoadOf(inductionExpr->operands[1].get(), induction)) {
                stepValue = inductionExpr->operands[0].get();
            }
        } else if (inductionExpr->op == "-" &&
                   isLoadOf(inductionExpr->operands[0].get(), induction)) {
            stepValue = inductionExpr->operands[1].get();
            negateStepValue = true;
        }
    }

    for (const StatementRef& item : body) {
        if (item.stmt == inductionUpdate) continue;
        std::string accumulator;
        const MirExpr* assigned = assignedScalarExpr(*item.stmt, accumulator);
        if (!assigned || accumulator.empty() || accumulator == induction ||
            localNames.count(accumulator) != 0 ||
            !latestScalarDefinition(prefix, accumulator)) {
            continue;
        }

        const MirExpr* base = nullptr;
        const MirExpr* contribution = nullptr;
        const MirExpr* modulus = nullptr;
        if (extractPolynomialUpdate(assigned, accumulator, base, contribution,
                                    modulus) &&
            !exprHasSideEffects(*base) && !exprHasSideEffects(*contribution) &&
            (!modulus || (!exprHasSideEffects(*modulus) &&
                          !exprReadsName(modulus, accumulator))) &&
            allRecognized(body, {item.stmt, inductionUpdate})) {
            proof.kind = ArithmeticRecurrenceKind::PolynomialRollingHash;
            proof.anchor = &loop;
            proof.stateRoles = {{"accumulator", accumulator},
                                {"induction", induction}};
            proof.facts["base"] = exprSummary(*base);
            proof.facts["contribution"] = exprSummary(*contribution);
            proof.facts["modulus"] = modulus ? exprSummary(*modulus) : "2^word";
            proof.transition = "hash becomes hash*base plus the next contribution";
            proof.measure = "canonical induction advances by " + step;
            proof.invariant = "hash is the ordered polynomial prefix recurrence";
            proof.effectBoundary =
                "one scalar recurrence with readonly contribution memory";
            proof.guardPolicy = "annotation only; ordered evaluation is preserved";
            proof.proofKind = "ordered_affine_polynomial_recurrence";
            return true;
        }

        for (const std::string& op : {std::string("+"), std::string("^")}) {
            contribution = nullptr;
            if (!extractAccumulatorOperand(assigned, op, accumulator,
                                           contribution) ||
                exprHasSideEffects(*contribution) ||
                !allRecognized(body, {item.stmt, inductionUpdate})) {
                continue;
            }
            proof.kind = ArithmeticRecurrenceKind::ChecksumReduction;
            proof.anchor = &loop;
            proof.stateRoles = {{"accumulator", accumulator},
                                {"induction", induction}};
            proof.expressionRoles["contribution"] = contribution;
            if (initialInduction) {
                proof.expressionRoles["initial_induction"] = initialInduction;
            }
            if (stepValue) {
                proof.expressionRoles["step_value"] = stepValue;
                proof.facts["step_sign"] = negateStepValue ? "-" : "+";
            }
            proof.facts["operation"] = op;
            proof.facts["contribution"] = exprSummary(*contribution);
            proof.transition = "accumulator combines the next contribution with " +
                               op;
            proof.measure = "canonical induction advances by " + step;
            proof.invariant = "accumulator is the ordered prefix reduction";
            proof.effectBoundary =
                "one scalar reduction with readonly contribution memory";
            proof.guardPolicy = "annotation only; source associativity is retained";
            proof.proofKind = op == "+" ? "ordered_additive_prefix_reduction"
                                        : "ordered_xor_prefix_reduction";
            return true;
        }
    }
    return false;
}

void proveBlock(const MirStmt& block,
                std::vector<ArithmeticRecurrenceProof>& proofs);

void proveNested(const MirStmt& stmt,
                 std::vector<ArithmeticRecurrenceProof>& proofs) {
    if (stmt.kind == MirStmtKind::Block) proveBlock(stmt, proofs);
    if (stmt.thenStmt) proveNested(*stmt.thenStmt, proofs);
    if (stmt.elseStmt) proveNested(*stmt.elseStmt, proofs);
    if (stmt.body) proveNested(*stmt.body, proofs);
}

void proveBlock(const MirStmt& block,
                std::vector<ArithmeticRecurrenceProof>& proofs) {
    Prefix prefix;
    for (const MirStmtPtr& child : block.statements) {
        if (!child) continue;
        if (child->kind == MirStmtKind::While) {
            ArithmeticRecurrenceProof proof;
            if (provePowerOfTwoDivisionImpl(*child, prefix, proof) ||
                proveGcd(*child, proof) || provePowmod(*child, prefix, proof) ||
                proveLinearReduction(*child, prefix, proof)) {
                proofs.push_back(std::move(proof));
            }
        }
        proveNested(*child, proofs);
        prefix.push_back(child.get());
    }
}

}  // namespace

bool provePowerOfTwoDivision(
    const MirStmt& loop, const std::vector<const MirStmt*>& prefix,
    ArithmeticRecurrenceProof& proof) {
    return provePowerOfTwoDivisionImpl(loop, prefix, proof);
}

std::vector<ArithmeticRecurrenceProof> proveLoopArithmeticRecurrences(
    const MirFunction& function) {
    std::vector<ArithmeticRecurrenceProof> proofs;
    if (function.body) proveNested(*function.body, proofs);
    return proofs;
}

}  // namespace mc::mir_detail::recurrence_detail

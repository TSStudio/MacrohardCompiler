#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail {

namespace {

using recurrence_detail::ArithmeticRecurrenceKind;
using recurrence_detail::ArithmeticRecurrenceProof;

struct PowerOfTwoDigitSummary {
    std::size_t parameterCount = 0;
    std::size_t valueParameter = 0;
    std::size_t countParameter = 0;
    int shift = 0;
};

MirExprPtr makeSelect(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr thenExpr, MirExprPtr elseExpr) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = loc;
    result->type = Type::intType();
    result->operands.push_back(std::move(condition));
    result->operands.push_back(std::move(thenExpr));
    result->operands.push_back(std::move(elseExpr));
    return result;
}

MirStmtPtr buildPowerOfTwoDivisionClosedForm(
    const MirStmt& loop, const ArithmeticRecurrenceProof& proof) {
    const std::string* state = proof.state("value");
    const std::string* induction = proof.state("induction");
    const MirExpr* bound = proof.expression("iteration_bound");
    auto shift = proof.facts.find("shift");
    if (!state || !induction || !bound || shift == proof.facts.end()) {
        return nullptr;
    }

    auto recurrence = std::make_unique<MirExpr>();
    recurrence->kind = MirExprKind::ArithmeticRecurrence;
    recurrence->loc = loop.loc;
    recurrence->type = Type::intType();
    recurrence->op = "signed-divide-power-of-two";
    recurrence->value = shift->second;
    recurrence->metadata["proof_kind"] = proof.proofKind;
    recurrence->operands.push_back(
        makeScalarLoad(loop.loc, *state, Type::intType()));
    recurrence->operands.push_back(cloneMirExpr(*bound));

    MirStmtPtr replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loop.loc;
    replacement->metadata = loop.metadata;
    replacement->metadata["arithmetic_recurrence_collapsed"] = "true";
    replacement->metadata["recurrence_closed_form"] =
        "signed-divide-power-of-two";

    MirStmtPtr stateUpdate = makeScalarStore(
        loop.loc, *state, Type::intType(), std::move(recurrence));
    stateUpdate->metadata["recurrence_role"] = "state";
    replacement->statements.push_back(std::move(stateUpdate));

    MirExprPtr positive = makeBinaryExpr(
        loop.loc, ">", cloneMirExpr(*bound), makeIntConst(loop.loc, 0));
    MirExprPtr finalInduction = makeSelect(
        loop.loc, std::move(positive), cloneMirExpr(*bound),
        makeIntConst(loop.loc, 0));
    MirStmtPtr inductionUpdate = makeScalarStore(
        loop.loc, *induction, Type::intType(), std::move(finalInduction));
    inductionUpdate->metadata["recurrence_role"] = "induction-exit";
    replacement->statements.push_back(std::move(inductionUpdate));
    return replacement;
}

bool matchRadixRemainderUpdate(const MirExpr& expression,
                               const std::string& state,
                               std::int64_t& radix) {
    if (expression.kind != MirExprKind::Binary || expression.op != "+" ||
        expression.operands.size() != 2) {
        return false;
    }

    std::int64_t multiplier = 0;
    std::int64_t divisor = 0;
    for (const MirExprPtr& operand : expression.operands) {
        if (operand->kind != MirExprKind::Binary ||
            operand->operands.size() != 2) {
            continue;
        }
        const MirExpr* value = nullptr;
        const MirExpr* constant = nullptr;
        if (operand->op == "*" && isScalarConst(*operand->operands[0])) {
            constant = operand->operands[0].get();
            value = operand->operands[1].get();
        } else if (operand->op == "*" && isScalarConst(*operand->operands[1])) {
            constant = operand->operands[1].get();
            value = operand->operands[0].get();
        }
        const std::string* loadedValue = value ? scalarLoadName(value) : nullptr;
        if (constant && loadedValue && *loadedValue == state &&
            intValue(*constant) > 1) {
            multiplier = intValue(*constant);
            continue;
        }
        if (operand->op == "%" && isScalarConst(*operand->operands[1]) &&
            scalarLoadName(operand->operands[0].get()) &&
            *scalarLoadName(operand->operands[0].get()) == state &&
            intValue(*operand->operands[1]) > 1) {
            divisor = intValue(*operand->operands[1]);
        }
    }
    if (multiplier <= 1 || multiplier != divisor) return false;
    radix = multiplier;
    return true;
}

bool matchIncrement(const MirExpr& expression, const std::string& induction) {
    if (expression.kind != MirExprKind::Binary || expression.op != "+" ||
        expression.operands.size() != 2) {
        return false;
    }
    for (std::size_t index = 0; index < expression.operands.size(); ++index) {
        if (!isScalarConst(*expression.operands[index]) ||
            intValue(*expression.operands[index]) != 1) {
            continue;
        }
        const MirExpr& other = *expression.operands[1 - index];
        if (scalarLoadName(&other) && *scalarLoadName(&other) == induction) {
            return true;
        }
    }
    return false;
}

bool pureRecurrenceInitializer(const MirInit* initializer) {
    if (!initializer) return true;
    if (initializer->expr && exprHasSideEffects(*initializer->expr)) {
        return false;
    }
    for (const MirInitPtr& child : initializer->children) {
        if (!pureRecurrenceInitializer(child.get())) return false;
    }
    return true;
}

bool transparentRecurrenceStatement(const MirStmt& statement) {
    switch (statement.kind) {
        case MirStmtKind::Nop:
            return true;
        case MirStmtKind::Eval:
            return statement.expr && !exprHasSideEffects(*statement.expr);
        case MirStmtKind::Local:
            return !statement.local.type.isArray() &&
                   pureRecurrenceInitializer(statement.local.init.get());
        case MirStmtKind::Block:
            for (const MirStmtPtr& child : statement.statements) {
                if (!child || !transparentRecurrenceStatement(*child)) return false;
            }
            return true;
        case MirStmtKind::If:
            return statement.condition &&
                   !exprHasSideEffects(*statement.condition) && statement.thenStmt &&
                   transparentRecurrenceStatement(*statement.thenStmt) &&
                   (!statement.elseStmt ||
                    transparentRecurrenceStatement(*statement.elseStmt));
        default:
            return false;
    }
}

void collectRecurrenceLocals(const MirStmt& statement,
                             std::set<std::string>& locals) {
    if (statement.kind == MirStmtKind::Local) {
        locals.insert(statement.local.name);
    }
    if (statement.thenStmt) collectRecurrenceLocals(*statement.thenStmt, locals);
    if (statement.elseStmt) collectRecurrenceLocals(*statement.elseStmt, locals);
    if (statement.body) collectRecurrenceLocals(*statement.body, locals);
    for (const MirStmtPtr& child : statement.statements) {
        if (child) collectRecurrenceLocals(*child, locals);
    }
}

MirStmtPtr collapseBoundedScalarRecurrence(const MirStmt& loop) {
    // This is an A53 code-size budget, not a semantic matching condition.  A
    // larger recurrence remains valid but is intentionally left as a loop.
    constexpr std::int64_t kA53MaxGuardedRecurrenceCopies = 8;
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
        loop.metadata.find("canonical") == loop.metadata.end() ||
        loop.metadata.at("canonical") != "true" ||
        loop.metadata.find("induction") == loop.metadata.end() ||
        loop.metadata.find("lower") == loop.metadata.end() ||
        loop.metadata.find("step") == loop.metadata.end() ||
        loop.metadata.at("step") != "1" || stmtHasCall(loop) ||
        stmtHasBreakOrContinue(loop)) {
        return nullptr;
    }
    const std::string induction = loop.metadata.at("induction");
    std::int64_t lower = 0;
    if (!parseExactInt(loop.metadata.at("lower"), lower) ||
        !scalarLoadName(loop.condition->operands[0].get()) ||
        *scalarLoadName(loop.condition->operands[0].get()) != induction ||
        exprHasSideEffects(*loop.condition->operands[1])) {
        return nullptr;
    }
    const MirExpr& bound = *loop.condition->operands[1];
    const IntegerRange boundRange =
        integerRangeOf(bound);
    if (!boundRange.isBounded() || boundRange.lower < lower ||
        boundRange.upper - lower > kA53MaxGuardedRecurrenceCopies) {
        return nullptr;
    }

    const MirExpr* stateUpdate = nullptr;
    const MirExpr* inductionUpdate = nullptr;
    std::string state;
    std::int64_t radix = 0;
    std::set<std::string> loopLocals;
    collectRecurrenceLocals(*loop.body, loopLocals);
    if (loopLocals.count(induction) != 0) return nullptr;
    for (const MirStmtPtr& statement : loop.body->statements) {
        if (!statement || statement->kind == MirStmtKind::Nop) continue;
        if (transparentRecurrenceStatement(*statement)) continue;
        if (statement->kind != MirStmtKind::Store || !statement->address ||
            !statement->address->type.isScalar() ||
            statement->address->type.scalar != ScalarKind::Int ||
            !statement->address->indices.empty() || !statement->expr ||
            !statement->expr->type.isScalar() ||
            statement->expr->type.scalar != ScalarKind::Int) {
            return nullptr;
        }
        if (statement->address->name == induction) {
            if (inductionUpdate || !matchIncrement(*statement->expr, induction)) {
                return nullptr;
            }
            inductionUpdate = statement->expr.get();
            continue;
        }
        if (stateUpdate || state.empty()) {
            if (stateUpdate) return nullptr;
            state = statement->address->name;
        }
        if (exprHasSideEffects(*statement->expr) ||
            !exprReadsName(statement->expr.get(), state) ||
            exprReadsName(statement->expr.get(), induction) ||
            std::any_of(loopLocals.begin(), loopLocals.end(),
                        [&](const std::string& local) {
                            return exprReadsName(statement->expr.get(), local);
                        })) {
            return nullptr;
        }
        matchRadixRemainderUpdate(*statement->expr, state, radix);
        stateUpdate = statement->expr.get();
    }
    if (state.empty() || !stateUpdate || !inductionUpdate ||
        exprReadsName(&bound, state) || exprReadsName(&bound, induction)) {
        return nullptr;
    }

    const SourceLocation loc = loop.loc;
    MirStmtPtr replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loop.loc;
    replacement->metadata = loop.metadata;
    replacement->metadata["bounded_recurrence_unrolled"] =
        radix > 1 ? "signed-radix-plus-remainder" : "pure-scalar-step";
    replacement->metadata["recurrence_proof"] =
        "bounded-trip-count-and-preserved-i32-step-expression";
    replacement->metadata["recurrence_state"] = state;
    if (radix > 1) {
        replacement->metadata["recurrence_radix"] = std::to_string(radix);
    }
    replacement->metadata["recurrence_count"] =
        exprSummary(bound) + "-" + std::to_string(lower);
    for (std::int64_t iteration = 0;
         iteration < boundRange.upper - lower; ++iteration) {
        auto guardedUpdate = std::make_unique<MirStmt>();
        guardedUpdate->kind = MirStmtKind::If;
        guardedUpdate->loc = loc;
        guardedUpdate->condition = makeBinaryExpr(
            loc, ">", cloneMirExpr(*loop.condition->operands[1]),
            makeIntConst(loc, lower + iteration));
        guardedUpdate->thenStmt = makeScalarStore(
            loc, state, Type::intType(), cloneMirExpr(*stateUpdate));
        guardedUpdate->metadata["bounded_recurrence_step"] =
            std::to_string(iteration);
        replacement->statements.push_back(std::move(guardedUpdate));
    }
    replacement->statements.push_back(makeScalarStore(
        loc, induction, Type::intType(),
        cloneMirExpr(*loop.condition->operands[1])));
    return replacement;
}

bool provablyNonnegative(const MirExpr& expr) {
    if (isScalarConst(expr)) return intValue(expr) >= 0;
    if (expr.metadata.count("nonnegative") != 0 &&
        expr.metadata.at("nonnegative") == "true") {
        return true;
    }
    if (expr.kind == MirExprKind::Unary && expr.op == "!") return true;
    if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) {
        return false;
    }
    if (expr.op == "==" || expr.op == "!=" || expr.op == "<" ||
        expr.op == "<=" || expr.op == ">" || expr.op == ">=" ||
        expr.op == "&&" || expr.op == "||") {
        return true;
    }
    if (expr.op == "&" && isScalarConst(*expr.operands[1])) {
        const std::int64_t mask = intValue(*expr.operands[1]);
        return mask >= 0 && mask <= std::numeric_limits<std::int32_t>::max();
    }
    if (expr.op == "%" && isScalarConst(*expr.operands[1]) &&
        intValue(*expr.operands[1]) > 0) {
        return provablyNonnegative(*expr.operands[0]);
    }
    return false;
}

const std::string* scalarParameterName(const MirExpr* expr,
                                       const MirFunction& function,
                                       std::size_t& parameter) {
    const std::string* name = scalarLoadName(expr);
    if (!name) return nullptr;
    for (std::size_t index = 0; index < function.params.size(); ++index) {
        if (function.params[index].name == *name &&
            function.params[index].type.isScalar() &&
            function.params[index].type.scalar == ScalarKind::Int) {
            parameter = index;
            return name;
        }
    }
    return nullptr;
}

void collectSummaryStatements(const MirStmt& statement,
                              std::vector<const MirStmt*>& statements) {
    statements.push_back(&statement);
    if (statement.thenStmt) {
        collectSummaryStatements(*statement.thenStmt, statements);
    }
    if (statement.elseStmt) {
        collectSummaryStatements(*statement.elseStmt, statements);
    }
    if (statement.body) collectSummaryStatements(*statement.body, statements);
    for (const MirStmtPtr& child : statement.statements) {
        collectSummaryStatements(*child, statements);
    }
}

bool summarizePowerOfTwoDigitHelper(const MirFunction& function,
                                    PowerOfTwoDigitSummary& summary) {
    if (!function.body || !function.returnType.isScalar() ||
        function.returnType.scalar != ScalarKind::Int ||
        function.params.empty() || stmtHasCall(*function.body) ||
        stmtHasBreakOrContinue(*function.body)) {
        return false;
    }
    for (const ParameterInfo& parameter : function.params) {
        if (!parameter.type.isScalar()) return false;
    }

    std::vector<const MirStmt*> statements;
    collectSummaryStatements(*function.body, statements);
    std::set<std::string> parameterNames;
    for (const ParameterInfo& parameter : function.params) {
        parameterNames.insert(parameter.name);
    }
    const MirExpr* recurrence = nullptr;
    const MirExpr* returned = nullptr;
    std::string state;
    for (const MirStmt* statement : statements) {
        switch (statement->kind) {
            case MirStmtKind::Nop:
            case MirStmtKind::Block:
                break;
            case MirStmtKind::Local:
                if (!statement->local.type.isScalar() ||
                    parameterNames.count(statement->local.name) != 0 ||
                    (statement->local.init && statement->local.init->expr &&
                     exprHasSideEffects(*statement->local.init->expr))) {
                    return false;
                }
                break;
            case MirStmtKind::Store:
                if (!statement->address || !statement->address->indices.empty() ||
                    !statement->expr) {
                    return false;
                }
                if (statement->expr->kind == MirExprKind::ArithmeticRecurrence) {
                    if (recurrence) return false;
                    recurrence = statement->expr.get();
                    state = statement->address->name;
                } else if (statement->metadata.count("recurrence_role") == 0 ||
                           statement->metadata.at("recurrence_role") !=
                               "induction-exit") {
                    return false;
                }
                break;
            case MirStmtKind::Return:
                if (!statement->expr || returned) return false;
                returned = statement->expr.get();
                break;
            default:
                return false;
        }
    }

    if (!recurrence || !returned ||
        recurrence->op != "signed-divide-power-of-two" ||
        recurrence->operands.size() != 2 ||
        returned->kind != MirExprKind::Binary || returned->op != "%" ||
        returned->operands.size() != 2 ||
        !scalarLoadName(returned->operands[0].get()) ||
        *scalarLoadName(returned->operands[0].get()) != state ||
        !isScalarConst(*returned->operands[1])) {
        return false;
    }

    std::int64_t parsedShift = 0;
    if (!parseExactInt(recurrence->value, parsedShift) || parsedShift < 1 ||
        parsedShift > 30) {
        return false;
    }
    const std::int64_t divisor = std::int64_t{1} << parsedShift;
    if (intValue(*returned->operands[1]) != divisor) return false;

    std::size_t valueParameter = 0;
    std::size_t countParameter = 0;
    const std::string* valueName =
        scalarParameterName(recurrence->operands[0].get(), function,
                            valueParameter);
    const std::string* countName =
        scalarParameterName(recurrence->operands[1].get(), function,
                            countParameter);
    if (!valueName || !countName || *valueName != state) return false;

    summary.parameterCount = function.params.size();
    summary.valueParameter = valueParameter;
    summary.countParameter = countParameter;
    summary.shift = static_cast<int>(parsedShift);
    return true;
}

bool rewriteDigitCalls(
    MirExprPtr& expression,
    const std::unordered_map<std::string, PowerOfTwoDigitSummary>& summaries,
    bool permitReplacement) {
    if (!expression) return false;
    bool changed = false;
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            changed |= rewriteDigitCalls(index, summaries, permitReplacement);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        changed |= rewriteDigitCalls(operand, summaries, permitReplacement);
    }
    if (!permitReplacement || expression->kind != MirExprKind::Call) {
        return changed;
    }

    auto found = summaries.find(expression->callee);
    if (found == summaries.end()) return changed;
    const PowerOfTwoDigitSummary& summary = found->second;
    if (expression->operands.size() != summary.parameterCount ||
        summary.valueParameter >= expression->operands.size() ||
        summary.countParameter >= expression->operands.size()) {
        return changed;
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (exprHasSideEffects(*operand)) return changed;
    }
    const MirExpr& value = *expression->operands[summary.valueParameter];
    const MirExpr& count = *expression->operands[summary.countParameter];

    SourceLocation loc = expression->loc;
    auto quotient = std::make_unique<MirExpr>();
    quotient->kind = MirExprKind::ArithmeticRecurrence;
    quotient->loc = loc;
    quotient->type = Type::intType();
    quotient->op = "signed-divide-power-of-two";
    quotient->value = std::to_string(summary.shift);
    quotient->metadata["proof_kind"] =
        "pure_power_of_two_digit_helper_summary";
    quotient->operands.push_back(cloneMirExpr(value));
    quotient->operands.push_back(cloneMirExpr(count));

    const std::int64_t divisor = std::int64_t{1} << summary.shift;
    MirExprPtr result;
    if (provablyNonnegative(value)) {
        result = makeBinaryExpr(loc, "&", std::move(quotient),
                                makeIntConst(loc, divisor - 1));
        result->metadata["power_of_two_digit_lowering"] =
            "nonnegative-shift-mask";
    } else {
        result = makeBinaryExpr(loc, "%", std::move(quotient),
                                makeIntConst(loc, divisor));
        result->metadata["power_of_two_digit_lowering"] =
            "signed-truncating";
    }
    expression = std::move(result);
    return true;
}

bool rewriteDigitCalls(
    MirInit& initializer,
    const std::unordered_map<std::string, PowerOfTwoDigitSummary>& summaries,
    bool permitReplacement) {
    bool changed =
        rewriteDigitCalls(initializer.expr, summaries, permitReplacement);
    for (MirInitPtr& child : initializer.children) {
        changed |= rewriteDigitCalls(*child, summaries, permitReplacement);
    }
    return changed;
}

bool rewriteDigitCalls(
    MirStmt& statement,
    const std::unordered_map<std::string, PowerOfTwoDigitSummary>& summaries,
    bool insideLoop = false) {
    bool changed = false;
    const bool permitReplacement = !insideLoop;
    if (statement.local.init) {
        changed |= rewriteDigitCalls(*statement.local.init, summaries,
                                     permitReplacement);
    }
    auto rewriteAddress = [&](std::unique_ptr<MirAddress>& address) {
        if (!address) return;
        for (MirExprPtr& index : address->indices) {
            changed |= rewriteDigitCalls(index, summaries, permitReplacement);
        }
    };
    rewriteAddress(statement.address);
    rewriteAddress(statement.sourceAddress);
    rewriteAddress(statement.coefficientAddress);
    const bool nestedInsideLoop =
        insideLoop || statement.kind == MirStmtKind::While;
    changed |= rewriteDigitCalls(statement.expr, summaries, permitReplacement);
    changed |=
        rewriteDigitCalls(statement.secondaryExpr, summaries, permitReplacement);
    changed |= rewriteDigitCalls(statement.condition, summaries,
                                 !nestedInsideLoop);
    for (MirExprPtr& operand : statement.operands) {
        changed |= rewriteDigitCalls(operand, summaries, permitReplacement);
    }
    if (statement.thenStmt) {
        changed |= rewriteDigitCalls(*statement.thenStmt, summaries,
                                     nestedInsideLoop);
    }
    if (statement.elseStmt) {
        changed |= rewriteDigitCalls(*statement.elseStmt, summaries,
                                     nestedInsideLoop);
    }
    if (statement.body) {
        changed |= rewriteDigitCalls(*statement.body, summaries,
                                     nestedInsideLoop);
    }
    for (MirStmtPtr& child : statement.statements) {
        changed |= rewriteDigitCalls(*child, summaries, nestedInsideLoop);
    }
    return changed;
}

using RecurrenceProofs = std::vector<ArithmeticRecurrenceProof>;

const ArithmeticRecurrenceProof* proofForLoop(
    const MirStmt& loop, const RecurrenceProofs& proofs) {
    auto found = std::find_if(
        proofs.begin(), proofs.end(), [&](const ArithmeticRecurrenceProof& proof) {
            return proof.anchor == &loop;
        });
    return found == proofs.end() ? nullptr : &*found;
}

bool collapseInStmt(MirFunction& function, MirStmt& stmt,
                    const RecurrenceProofs& proofs);

bool collapseInBlock(MirFunction& function, MirStmt& block,
                     const RecurrenceProofs& proofs) {
    bool changed = false;
    std::vector<const MirStmt*> prefix;
    for (MirStmtPtr& child : block.statements) {
        if (!child) continue;
        if (child->kind == MirStmtKind::While) {
            bool replaced = false;
            if (const ArithmeticRecurrenceProof* reduction =
                    proofForLoop(*child, proofs)) {
                MirStmtPtr closed =
                    recurrence_detail::buildConstantAffineReductionClosedForm(
                        *child, *reduction);
                if (closed) {
                    function.metadata["constant_affine_reduction_collapsed"] =
                        "true";
                    child = std::move(closed);
                    changed = true;
                    replaced = true;
                }
            }
            ArithmeticRecurrenceProof proof;
            if (!replaced && recurrence_detail::provePowerOfTwoDivision(*child, prefix, proof) &&
                proof.kind == ArithmeticRecurrenceKind::PowerOfTwoDivision) {
                MirStmtPtr replacement =
                    buildPowerOfTwoDivisionClosedForm(*child, proof);
                if (replacement) {
                    recurrence_detail::recordArithmeticRecurrenceProof(function,
                                                                       proof);
                    replacement->metadata.insert(child->metadata.begin(),
                                                 child->metadata.end());
                    child = std::move(replacement);
                    changed = true;
                    replaced = true;
                }
            }
            if (!replaced) {
                MirStmtPtr closed = collapseBoundedScalarRecurrence(*child);
                if (closed) {
                    child = std::move(closed);
                    changed = true;
                }
            }
        }
        changed |= collapseInStmt(function, *child, proofs);
        prefix.push_back(child.get());
    }
    return changed;
}

bool collapseInStmt(MirFunction& function, MirStmt& stmt,
                    const RecurrenceProofs& proofs) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        changed |= collapseInBlock(function, stmt, proofs);
    }
    if (stmt.thenStmt) {
        changed |= collapseInStmt(function, *stmt.thenStmt, proofs);
    }
    if (stmt.elseStmt) {
        changed |= collapseInStmt(function, *stmt.elseStmt, proofs);
    }
    if (stmt.body) changed |= collapseInStmt(function, *stmt.body, proofs);
    return changed;
}

class ArithmeticRecurrenceCollapsePass final : public MirPass {
public:
    std::string name() const override {
        return "arithmetic-recurrence-collapse";
    }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (function.body) {
                RecurrenceProofs proofs =
                    recurrence_detail::proveLoopArithmeticRecurrences(function);
                changed |= collapseInStmt(function, *function.body, proofs);
            }
        }
        std::unordered_map<std::string, PowerOfTwoDigitSummary> summaries;
        for (const MirFunction& function : module.functions) {
            PowerOfTwoDigitSummary summary;
            if (summarizePowerOfTwoDigitHelper(function, summary)) {
                summaries.emplace(function.name, summary);
            }
        }
        if (!summaries.empty()) {
            for (MirFunction& function : module.functions) {
                if (function.body) {
                    changed |= rewriteDigitCalls(*function.body, summaries);
                }
            }
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(ArithmeticRecurrenceCollapsePass)

}  // namespace mc::mir_detail

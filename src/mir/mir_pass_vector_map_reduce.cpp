#include "mir_pass_support.h"

#include <limits>

namespace mc::mir_detail {
namespace {

bool zeroI64Local(const MirStmt& statement, std::string& name) {
    if (statement.kind != MirStmtKind::Local ||
        statement.local.type.scalar != ScalarKind::Int64 ||
        !statement.local.type.dims.empty() || !statement.local.init ||
        statement.local.init->kind != MirInitKind::Expr ||
        !statement.local.init->expr || !isZero(*statement.local.init->expr)) {
        return false;
    }
    name = statement.local.name;
    return true;
}

const MirExpr* signedWideContribution(const MirStmt& statement,
                                      const std::string& accumulator) {
    if (statement.kind != MirStmtKind::Store ||
        !isScalarAddressOf(statement.address.get(), accumulator) ||
        !statement.expr || statement.expr->kind != MirExprKind::Binary ||
        statement.expr->op != "+" || statement.expr->operands.size() != 2) {
        return nullptr;
    }
    const MirExpr* contribution = nullptr;
    for (std::size_t index = 0; index < 2; ++index) {
        const MirExpr* candidate = statement.expr->operands[index].get();
        const MirExpr* other = statement.expr->operands[1 - index].get();
        if (isLoadOf(other, accumulator) && candidate->kind == MirExprKind::Cast &&
            candidate->op == "sext" && candidate->operands.size() == 1 &&
            candidate->operands[0]->type.scalar == ScalarKind::Int) {
            contribution = candidate->operands[0].get();
        }
    }
    return contribution;
}

bool inductionStep(const MirStmt& statement, const std::string& induction,
                   MirExprPtr& step) {
    if (statement.kind != MirStmtKind::Store ||
        !isScalarAddressOf(statement.address.get(), induction) ||
        !statement.expr || statement.expr->kind != MirExprKind::Binary ||
        statement.expr->op != "+" || statement.expr->operands.size() != 2) {
        return false;
    }
    for (std::size_t index = 0; index < 2; ++index) {
        if (isLoadOf(statement.expr->operands[index].get(), induction)) {
            step = cloneMirExpr(*statement.expr->operands[1 - index]);
            return true;
        }
    }
    return false;
}

bool collectStraightLineStatements(
    const MirStmt& statement, std::vector<const MirStmt*>& leaves,
    std::unordered_map<std::string, const MirExpr*>& definitions) {
    if (statement.kind == MirStmtKind::Nop) return true;
    if (statement.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : statement.statements) {
            if (!collectStraightLineStatements(*child, leaves, definitions)) {
                return false;
            }
        }
        return true;
    }
    if (statement.kind == MirStmtKind::Local) {
        if (!statement.local.type.isScalar() ||
            statement.local.type.scalar != ScalarKind::Int ||
            !statement.local.init ||
            statement.local.init->kind != MirInitKind::Expr ||
            !statement.local.init->expr ||
            exprHasSideEffects(*statement.local.init->expr) ||
            !definitions.emplace(statement.local.name,
                                 statement.local.init->expr.get())
                 .second) {
            return false;
        }
        leaves.push_back(&statement);
        return true;
    }
    if (statement.kind != MirStmtKind::Store || !statement.address ||
        !statement.address->indices.empty() || !statement.expr ||
        exprHasSideEffects(*statement.expr)) {
        return false;
    }
    leaves.push_back(&statement);
    return true;
}

MirExprPtr expandPureLocals(
    const MirExpr& expression,
    const std::unordered_map<std::string, const MirExpr*>& definitions,
    std::set<std::string>& active, std::size_t& budget) {
    if (budget++ > 192) return nullptr;
    const std::string* loaded = scalarLoadName(&expression);
    if (loaded) {
        auto found = definitions.find(*loaded);
        if (found != definitions.end()) {
            if (!active.insert(*loaded).second) return nullptr;
            MirExprPtr expanded =
                expandPureLocals(*found->second, definitions, active, budget);
            active.erase(*loaded);
            return expanded;
        }
    }
    MirExprPtr result = cloneMirExpr(expression);
    for (std::size_t index = 0; index < result->operands.size(); ++index) {
        MirExprPtr expanded = expandPureLocals(
            *expression.operands[index], definitions, active, budget);
        if (!expanded) return nullptr;
        result->operands[index] = std::move(expanded);
    }
    if (result->address) {
        for (std::size_t index = 0; index < result->address->indices.size();
             ++index) {
            MirExprPtr expanded = expandPureLocals(
                *expression.address->indices[index], definitions, active,
                budget);
            if (!expanded) return nullptr;
            result->address->indices[index] = std::move(expanded);
        }
    }
    return result;
}

bool sameExpression(const MirExpr& lhs, const MirExpr& rhs) {
    return sameVectorExpr(lhs, rhs);
}

bool minMaxSelect(const MirExpr& expression) {
    if (expression.kind != MirExprKind::Select ||
        expression.operands.size() != 3) {
        return false;
    }
    const MirExpr& condition = *expression.operands[0];
    if (condition.kind != MirExprKind::Binary ||
        condition.operands.size() != 2 ||
        (condition.op != "<" && condition.op != "<=" &&
         condition.op != ">" && condition.op != ">=")) {
        return false;
    }
    const bool direct =
        sameExpression(*condition.operands[0], *expression.operands[1]) &&
        sameExpression(*condition.operands[1], *expression.operands[2]);
    const bool reversed =
        sameExpression(*condition.operands[0], *expression.operands[2]) &&
        sameExpression(*condition.operands[1], *expression.operands[1]);
    return direct || reversed;
}

bool vectorizableExpression(const MirExpr& expression,
                            const std::string& induction,
                            const std::set<std::string>& parameters) {
    if (expression.type.scalar != ScalarKind::Int ||
        !expression.type.dims.empty()) {
        return false;
    }
    if (isScalarConst(expression)) return true;
    const std::string* loaded = scalarLoadName(&expression);
    if (loaded) {
        return *loaded == induction || parameters.count(*loaded) != 0;
    }
    if (expression.kind == MirExprKind::Unary) {
        return expression.operands.size() == 1 &&
               (expression.op == "+" || expression.op == "-") &&
               vectorizableExpression(*expression.operands[0], induction,
                                      parameters);
    }
    if (expression.kind == MirExprKind::Select) {
        return minMaxSelect(expression) &&
               vectorizableExpression(*expression.operands[1], induction,
                                      parameters) &&
               vectorizableExpression(*expression.operands[2], induction,
                                      parameters);
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2) {
        return false;
    }
    static const std::set<std::string> binary = {
        "+", "-", "*", "&", "|", "^"};
    if (binary.count(expression.op) != 0) {
        return vectorizableExpression(*expression.operands[0], induction,
                                      parameters) &&
               vectorizableExpression(*expression.operands[1], induction,
                                      parameters);
    }
    if (expression.op == "/" || expression.op == "%") {
        return vectorizableExpression(*expression.operands[0], induction,
                                      parameters) &&
               isScalarConst(*expression.operands[1]) &&
               intValue(*expression.operands[1]) > 1 &&
               intValue(*expression.operands[1]) <=
                   std::numeric_limits<std::int32_t>::max();
    }
    if (expression.op == "<<" || expression.op == ">>") {
        return vectorizableExpression(*expression.operands[0], induction,
                                      parameters) &&
               isScalarConst(*expression.operands[1]) &&
               intValue(*expression.operands[1]) >= 0 &&
               intValue(*expression.operands[1]) < 32;
    }
    return false;
}

bool matchReturn(const MirStmt& statement, const std::string& accumulator,
                 std::int64_t& modulus) {
    if (statement.kind != MirStmtKind::Return || !statement.expr ||
        statement.expr->kind != MirExprKind::Cast ||
        statement.expr->op != "trunc" ||
        statement.expr->operands.size() != 1) {
        return false;
    }
    const MirExpr& remainder = *statement.expr->operands[0];
    if (remainder.kind != MirExprKind::Binary || remainder.op != "%" ||
        remainder.operands.size() != 2 ||
        !isLoadOf(remainder.operands[0].get(), accumulator) ||
        !isScalarConst(*remainder.operands[1])) {
        return false;
    }
    modulus = intValue(*remainder.operands[1]);
    return modulus > 1 &&
           modulus <= std::numeric_limits<std::int32_t>::max();
}

bool vectorizeWorker(MirFunction& function) {
    if (function.metadata["parallel_worker"] != "true" || !function.body ||
        function.body->kind != MirStmtKind::Block) {
        return false;
    }

    std::vector<std::string> zeroAccumulators;
    std::vector<MirStmt*> loops;
    std::vector<MirStmt*> returns;
    for (MirStmtPtr& statement : function.body->statements) {
        if (statement->kind == MirStmtKind::Nop) continue;
        std::string accumulator;
        if (zeroI64Local(*statement, accumulator)) {
            zeroAccumulators.push_back(std::move(accumulator));
        } else if (statement->kind == MirStmtKind::While) {
            loops.push_back(statement.get());
        } else if (statement->kind == MirStmtKind::Return) {
            returns.push_back(statement.get());
        } else {
            return false;
        }
    }
    if (zeroAccumulators.size() != 1 || loops.size() != 1 ||
        returns.size() != 1) {
        return false;
    }

    const std::string& accumulator = zeroAccumulators.front();
    MirStmt& loop = *loops.front();
    const std::string induction = loop.metadata["induction"];
    if (loop.metadata["parallel_worker_loop"] != "true" ||
        loop.metadata["parallel_reduction_op"] != "signed-mod+" ||
        loop.metadata["parallel_positive_step_guarded"] != "true" ||
        loop.metadata["canonical"] != "true" ||
        !loop.metadata["partial_unroll"].empty() || induction.empty() ||
        !loop.condition || loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
        !isLoadOf(loop.condition->operands[0].get(), induction) || !loop.body) {
        return false;
    }

    std::int64_t modulus = 0;
    if (!matchReturn(*returns.front(), accumulator, modulus)) return false;
    auto metadataModulus = loop.metadata.find("parallel_reduction_modulus");
    if (metadataModulus == loop.metadata.end() ||
        parseInt(metadataModulus->second) != modulus) {
        return false;
    }

    std::vector<const MirStmt*> leaves;
    std::unordered_map<std::string, const MirExpr*> definitions;
    if (!collectStraightLineStatements(*loop.body, leaves, definitions)) {
        return false;
    }
    const MirExpr* contribution = nullptr;
    MirExprPtr step;
    std::size_t recognizedStores = 0;
    for (const MirStmt* leaf : leaves) {
        if (leaf->kind == MirStmtKind::Local) continue;
        if (const MirExpr* candidate =
                signedWideContribution(*leaf, accumulator)) {
            if (contribution) return false;
            contribution = candidate;
            ++recognizedStores;
        } else if (inductionStep(*leaf, induction, step)) {
            ++recognizedStores;
        } else {
            return false;
        }
    }
    if (!contribution || !step || recognizedStores != 2) return false;

    const std::string* dynamicStep = nullptr;
    if (isScalarConst(*step)) {
        if (intValue(*step) <= 0) return false;
    } else {
        dynamicStep = scalarLoadName(step.get());
        if (!dynamicStep) return false;
    }

    std::set<std::string> parameters;
    for (const ParameterInfo& parameter : function.params) {
        if (!parameter.type.isScalar() ||
            parameter.type.scalar != ScalarKind::Int) {
            return false;
        }
        parameters.insert(parameter.name);
    }
    if (dynamicStep && parameters.count(*dynamicStep) == 0) return false;
    std::set<std::string> active;
    std::size_t budget = 0;
    MirExprPtr expanded =
        expandPureLocals(*contribution, definitions, active, budget);
    if (!expanded || expressionCost(*expanded) > 96 ||
        !vectorizableExpression(*expanded, induction, parameters)) {
        return false;
    }

    auto recurrence = std::make_unique<MirExpr>();
    recurrence->kind = MirExprKind::VectorMapReduce;
    recurrence->loc = loop.loc;
    recurrence->type = Type::intType();
    recurrence->op = "signed-add-mod";
    recurrence->value = std::to_string(modulus);
    recurrence->metadata["induction"] = induction;
    recurrence->metadata["proof"] =
        "pure-i32-expression;strict-positive-step;i64-exact-reduction";
    recurrence->operands.push_back(
        makeScalarLoad(loop.loc, induction, Type::intType()));
    recurrence->operands.push_back(
        cloneMirExpr(*loop.condition->operands[1]));
    recurrence->operands.push_back(std::move(step));
    recurrence->operands.push_back(std::move(expanded));

    auto returned = std::make_unique<MirStmt>();
    returned->kind = MirStmtKind::Return;
    returned->loc = loop.loc;
    returned->expr = std::move(recurrence);
    auto body = std::make_unique<MirStmt>();
    body->kind = MirStmtKind::Block;
    body->loc = function.body->loc;
    body->statements.push_back(std::move(returned));
    function.body = std::move(body);
    function.metadata["vector_map_reduction"] = "four-lane-i32-to-i64";
    return true;
}

class VectorizePureMapReductionPass final : public MirPass {
public:
    std::string name() const override {
        return "vectorize-pure-map-reduction";
    }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= vectorizeWorker(function);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(VectorizePureMapReductionPass)

}  // namespace mc::mir_detail

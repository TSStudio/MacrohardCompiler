#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

void collectLocalArrayNames(const MirStmt& statement,
                            std::set<std::string>& names) {
    if (statement.kind == MirStmtKind::Local &&
        !statement.local.type.dims.empty()) {
        names.insert(statement.local.name);
    }
    if (statement.thenStmt) collectLocalArrayNames(*statement.thenStmt, names);
    if (statement.elseStmt) collectLocalArrayNames(*statement.elseStmt, names);
    if (statement.body) collectLocalArrayNames(*statement.body, names);
    for (const MirStmtPtr& child : statement.statements) {
        collectLocalArrayNames(*child, names);
    }
}

bool isStableScalarExpr(const MirExpr& expression,
                        const std::string& induction) {
    if (expression.kind == MirExprKind::Const) return true;
    if (expression.kind == MirExprKind::Load) {
        return expression.address && expression.address->indices.empty() &&
               expression.address->name != induction;
    }
    if (expression.kind != MirExprKind::Unary &&
        expression.kind != MirExprKind::Binary &&
        expression.kind != MirExprKind::Select) {
        return false;
    }
    return std::all_of(
        expression.operands.begin(), expression.operands.end(),
        [&](const MirExprPtr& operand) {
            return operand && isStableScalarExpr(*operand, induction);
        });
}

MirExprPtr unitStrideBase(const MirExpr& expression,
                          const std::string& induction) {
    if (isLoadOf(&expression, induction)) {
        return makeIntConst(expression.loc, 0);
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2 || expression.op != "+") {
        return nullptr;
    }
    for (int side = 0; side < 2; ++side) {
        if (isLoadOf(expression.operands[side].get(), induction) &&
            isStableScalarExpr(*expression.operands[1 - side], induction)) {
            return cloneMirExpr(*expression.operands[1 - side]);
        }
    }
    return nullptr;
}

std::unique_ptr<MirAddress> copyBaseAddress(
    const MirAddress& address, const std::string& induction) {
    if (address.indices.empty()) return nullptr;
    for (std::size_t index = 0; index + 1 < address.indices.size(); ++index) {
        if (!isStableScalarExpr(*address.indices[index], induction)) return nullptr;
    }
    MirExprPtr base = unitStrideBase(*address.indices.back(), induction);
    if (!base) return nullptr;
    std::unique_ptr<MirAddress> result = cloneMirAddress(address);
    result->indices.back() = std::move(base);
    return result;
}

MirStmtPtr finalInductionStore(SourceLocation loc,
                               const std::string& induction,
                               const MirExpr& upper) {
    auto finalValue = std::make_unique<MirExpr>();
    finalValue->kind = MirExprKind::Select;
    finalValue->loc = loc;
    finalValue->type = Type::intType();
    finalValue->operands.push_back(makeBinaryExpr(
        loc, ">", cloneMirExpr(upper), makeIntConst(loc, 0)));
    finalValue->operands.push_back(cloneMirExpr(upper));
    finalValue->operands.push_back(makeIntConst(loc, 0));
    return makeScalarStore(loc, induction, Type::intType(),
                           std::move(finalValue));
}

bool tryVectorizeCopy(MirStmtPtr& loop,
                      const std::set<std::string>& localArrayNames) {
    if (!loop || loop->kind != MirStmtKind::While || !loop->condition ||
        !loop->body ||
        loop->metadata["canonical"] != "true" ||
        loop->metadata["lower"] != "0" || loop->metadata["step"] != "1" ||
        loop->metadata["bound_op"] != "<" ||
        loop->condition->kind != MirExprKind::Binary ||
        loop->condition->op != "<" ||
        loop->condition->operands.size() != 2 ||
        !isStableScalarExpr(*loop->condition->operands[1],
                            loop->metadata["induction"])) {
        return false;
    }
    std::vector<MirStmt*> statements;
    collectTransparentStatements(*loop->body, statements);
    if (statements.size() != 2) return false;
    const std::string induction = loop->metadata["induction"];
    const MirExpr& upper = *loop->condition->operands[1];
    // Four 128-bit transfers are enough to amortize the overlap checks on
    // targets with NEON.  Keep the threshold cost-based and independent of
    // source names or fixed benchmark shapes.
    constexpr std::int64_t kMinRuntimeCheckedVectorCopyElements = 16;
    if (isScalarConst(upper) &&
        intValue(upper) < kMinRuntimeCheckedVectorCopyElements) {
        return false;
    }
    MirStmt& store = *statements[0];
    MirStmt& latch = *statements[1];
    std::string step;
    if (induction.empty() ||
        !isLoadOf(loop->condition->operands[0].get(), induction) ||
        store.kind != MirStmtKind::Store || !store.address || !store.expr ||
        store.expr->kind != MirExprKind::Load || !store.expr->address ||
        store.expr->type.scalar != ScalarKind::Int ||
        !store.expr->type.isScalar() ||
        latch.kind != MirStmtKind::Store ||
        !isScalarAddressOf(latch.address.get(), induction) ||
        !matchStepExpr(latch.expr.get(), induction, step) || step != "1") {
        return false;
    }
    std::unique_ptr<MirAddress> destination =
        copyBaseAddress(*store.address, induction);
    std::unique_ptr<MirAddress> source =
        copyBaseAddress(*store.expr->address, induction);
    if (!destination || !source) return false;
    const std::string destinationName = destination->name;
    const std::string sourceName = source->name;
    const bool destinationIsLocal =
        localArrayNames.find(destinationName) != localArrayNames.end();
    const bool sourceIsDifferentObject = sourceName != destinationName;
    const bool noAlias = destinationIsLocal && sourceIsDifferentObject;

    auto vector = std::make_unique<MirStmt>();
    vector->kind = MirStmtKind::VectorMulAdd;
    vector->loc = loop->loc;
    vector->address = std::move(destination);
    vector->sourceAddress = std::move(source);
    vector->expr = cloneMirExpr(upper);
    vector->metadata["mode"] = "copy-forward-i32";
    if (noAlias) vector->metadata["mode"] = "copy-forward-i32-noalias";
    vector->metadata["vector_copy"] =
        noAlias ? "forward-i32-proven-noalias-v1"
                : "forward-i32-runtime-overlap-v1";
    vector->metadata["vector_width"] = "8";

    auto replacement = std::make_unique<MirStmt>();
    replacement->kind = MirStmtKind::Block;
    replacement->loc = loop->loc;
    replacement->metadata["vector_copy"] =
        noAlias ? "forward-i32-proven-noalias-v1"
                : "forward-i32-runtime-overlap-v1";
    replacement->statements.push_back(std::move(vector));
    replacement->statements.push_back(finalInductionStore(
        loop->loc, induction, upper));
    loop = std::move(replacement);
    return true;
}

bool vectorizeCopyStmt(MirStmtPtr& statement,
                       const std::set<std::string>& localArrayNames) {
    if (!statement) return false;
    bool changed = false;
    changed |= vectorizeCopyStmt(statement->thenStmt, localArrayNames);
    changed |= vectorizeCopyStmt(statement->elseStmt, localArrayNames);
    changed |= vectorizeCopyStmt(statement->body, localArrayNames);
    for (MirStmtPtr& child : statement->statements) {
        changed |= vectorizeCopyStmt(child, localArrayNames);
    }
    changed |= tryVectorizeCopy(statement, localArrayNames);
    return changed;
}

class VectorizeCopyPass final : public MirPass {
public:
    std::string name() const override { return "vectorize-copy"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            if (!function.body) continue;
            std::set<std::string> localArrayNames;
            collectLocalArrayNames(*function.body, localArrayNames);
            changed |= vectorizeCopyStmt(function.body, localArrayNames);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(VectorizeCopyPass)

}  // namespace mc::mir_detail

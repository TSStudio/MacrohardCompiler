#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

bool appendSemanticStatements(MirStmt& statement,
                              std::vector<MirStmt*>& statements) {
    if (statement.kind == MirStmtKind::Nop) return true;
    if (statement.kind != MirStmtKind::Block) {
        statements.push_back(&statement);
        return true;
    }
    if (std::any_of(statement.metadata.begin(), statement.metadata.end(),
                    [](const auto& entry) { return !entry.second.empty(); })) {
        return false;
    }
    for (MirStmtPtr& child : statement.statements) {
        if (!child || !appendSemanticStatements(*child, statements)) {
            return false;
        }
    }
    return true;
}

bool semanticStatements(MirStmt& block, std::vector<MirStmt*>& statements) {
    if (block.kind != MirStmtKind::Block) return false;
    for (MirStmtPtr& child : block.statements) {
        if (!child || !appendSemanticStatements(*child, statements)) {
            return false;
        }
    }
    return true;
}

bool sameLoopExtent(const MirStmt& lhs, const MirStmt& rhs) {
    return lhs.condition && rhs.condition &&
           lhs.condition->kind == MirExprKind::Binary &&
           rhs.condition->kind == MirExprKind::Binary &&
           lhs.condition->operands.size() == 2 &&
           rhs.condition->operands.size() == 2 &&
           sameVectorExpr(*lhs.condition->operands[1],
                          *rhs.condition->operands[1]);
}

bool unitLatch(const MirStmt& statement, const std::string& induction) {
    std::string step;
    return statement.kind == MirStmtKind::Store &&
           isScalarAddressOf(statement.address.get(), induction) &&
           statement.expr &&
           matchStepExpr(statement.expr.get(), induction, step) && step == "1";
}

MirStmt* uniqueCanonicalLoop(const std::vector<MirStmt*>& statements,
                             std::string& induction) {
    MirStmt* result = nullptr;
    for (MirStmt* statement : statements) {
        std::string candidate;
        if (!canonicalZeroBasedUnitLoop(*statement, candidate)) continue;
        if (result) return nullptr;
        result = statement;
        induction = std::move(candidate);
    }
    return result;
}

MirStmt* uniqueZeroDefinition(const std::vector<MirStmt*>& statements,
                              const std::string& name,
                              const MirStmt* excluded = nullptr) {
    MirStmt* result = nullptr;
    for (MirStmt* statement : statements) {
        if (statement == excluded || !scalarZeroDefinition(*statement, name)) {
            continue;
        }
        if (result) return nullptr;
        result = statement;
    }
    return result;
}

MirStmt* uniqueLatch(const std::vector<MirStmt*>& statements,
                     const std::string& induction) {
    MirStmt* result = nullptr;
    for (MirStmt* statement : statements) {
        if (!unitLatch(*statement, induction)) continue;
        if (result) return nullptr;
        result = statement;
    }
    return result;
}

std::size_t positionOf(const std::vector<MirStmt*>& statements,
                       const MirStmt* target) {
    auto found = std::find(statements.begin(), statements.end(), target);
    return found == statements.end()
               ? statements.size()
               : static_cast<std::size_t>(found - statements.begin());
}

bool allRolesConsumed(const std::vector<MirStmt*>& statements,
                      std::initializer_list<const MirStmt*> roles) {
    std::set<const MirStmt*> roleSet(roles);
    return roleSet.size() == statements.size() &&
           std::all_of(statements.begin(), statements.end(),
                       [&](const MirStmt* statement) {
                           return roleSet.count(statement) != 0;
                       });
}

bool rowBase(const MirAddress* address, const std::string& row) {
    return address && address->indices.size() == 2 &&
           isLoadOf(address->indices[0].get(), row) &&
           isIntegerConstant(address->indices[1].get(), 0);
}

const MirAddress* addressExpression(const MirExpr* expression) {
    return expression && expression->kind == MirExprKind::Address
               ? expression->address.get()
               : nullptr;
}

bool symmetricRowPair(const MirAddress* lhs, const MirAddress* rhs,
                      const std::string& row, const std::string& column) {
    if (!lhs || !rhs || lhs->name != rhs->name) return false;
    return (rowBase(lhs, row) && rowBase(rhs, column)) ||
           (rowBase(lhs, column) && rowBase(rhs, row));
}

bool rewriteScalarDefinition(MirStmt& definition, const std::string& row) {
    MirExprPtr value =
        makeScalarLoad(definition.loc, row, Type::intType());
    if (definition.kind == MirStmtKind::Store && definition.address &&
        definition.address->indices.empty()) {
        definition.expr = std::move(value);
        return true;
    }
    if (definition.kind == MirStmtKind::Local && definition.local.init &&
        definition.local.init->kind == MirInitKind::Expr) {
        definition.local.init->expr = std::move(value);
        return true;
    }
    return false;
}

bool insertAfter(MirStmt& statement, const MirStmt* target,
                 const MirStmt& replacement) {
    if (statement.kind != MirStmtKind::Block) return false;
    for (std::size_t index = 0; index < statement.statements.size(); ++index) {
        if (statement.statements[index].get() == target) {
            statement.statements.insert(statement.statements.begin() + index + 1,
                                        cloneMirStmt(replacement));
            return true;
        }
        if (statement.statements[index]->kind == MirStmtKind::Block &&
            insertAfter(*statement.statements[index], target, replacement)) {
            return true;
        }
    }
    return false;
}

bool transformLoop(MirStmt& outer,
                   const std::unordered_map<std::string, Type>& matrices) {
    std::string row;
    if (!canonicalZeroBasedUnitLoop(outer, row) || !outer.body) return false;

    std::vector<MirStmt*> outerStatements;
    if (!semanticStatements(*outer.body, outerStatements)) return false;
    std::string column;
    MirStmt* inner = uniqueCanonicalLoop(outerStatements, column);
    MirStmt* columnInit =
        inner ? uniqueZeroDefinition(outerStatements, column, inner) : nullptr;
    MirStmt* rowLatch = uniqueLatch(outerStatements, row);
    if (!inner || !columnInit || !rowLatch || !inner->body ||
        !sameLoopExtent(outer, *inner) ||
        positionOf(outerStatements, columnInit) >=
            positionOf(outerStatements, inner) ||
        positionOf(outerStatements, inner) >=
            positionOf(outerStatements, rowLatch)) {
        return false;
    }

    std::vector<MirStmt*> innerStatements;
    if (!semanticStatements(*inner->body, innerStatements)) return false;
    MirStmt* columnLatch = uniqueLatch(innerStatements, column);
    MirStmt* vector = nullptr;
    MirStmt* output = nullptr;
    MirStmt* reductionInit = nullptr;
    std::string reduction;
    for (MirStmt* statement : innerStatements) {
        auto mode = statement->metadata.find("mode");
        auto reduced = statement->metadata.find("reduction");
        if (statement->kind == MirStmtKind::VectorMulAdd &&
            mode != statement->metadata.end() &&
            mode->second == "conditional-dot-i32" &&
            reduced != statement->metadata.end() &&
            !reduced->second.empty()) {
            if (vector) return false;
            vector = statement;
            reduction = reduced->second;
        }
    }
    if (!vector || !columnLatch || reduction.empty()) return false;
    reductionInit = uniqueZeroDefinition(innerStatements, reduction, vector);
    for (MirStmt* statement : innerStatements) {
        if (statement->kind != MirStmtKind::Store || !statement->address ||
            statement->address->indices.size() != 2 || !statement->expr ||
            !isLoadOf(statement->expr.get(), reduction) ||
            !isLoadOf(statement->address->indices[0].get(), row) ||
            !isLoadOf(statement->address->indices[1].get(), column)) {
            continue;
        }
        if (output) return false;
        output = statement;
    }
    if (!reductionInit || !output ||
        !allRolesConsumed(innerStatements,
                          {reductionInit, vector, output, columnLatch}) ||
        positionOf(innerStatements, reductionInit) >=
            positionOf(innerStatements, vector) ||
        positionOf(innerStatements, vector) >=
            positionOf(innerStatements, output) ||
        positionOf(innerStatements, output) >=
            positionOf(innerStatements, columnLatch)) {
        return false;
    }

    const MirAddress* productRhs = addressExpression(vector->condition.get());
    if (!symmetricRowPair(vector->address.get(), vector->sourceAddress.get(),
                          row, column) ||
        !symmetricRowPair(vector->coefficientAddress.get(), productRhs, row,
                          column)) {
        return false;
    }
    auto outputType = matrices.find(output->address->name);
    auto maskType = matrices.find(vector->address->name);
    auto productType = matrices.find(vector->coefficientAddress->name);
    if (outputType == matrices.end() || maskType == matrices.end() ||
        productType == matrices.end() || outputType->second.dims.size() != 2 ||
        outputType->second.dims[0] != outputType->second.dims[1] ||
        outputType->second.dims != maskType->second.dims ||
        outputType->second.dims != productType->second.dims ||
        output->address->name == vector->address->name ||
        output->address->name == vector->coefficientAddress->name ||
        !vector->expr || !outer.condition ||
        !sameVectorExpr(*vector->expr, *outer.condition->operands[1])) {
        return false;
    }

    MirStmtPtr mirror = cloneMirStmt(*output);
    std::swap(mirror->address->indices[0], mirror->address->indices[1]);
    mirror->metadata["symmetric_pair_store"] = "mirror";
    output->metadata["symmetric_pair_store"] = "forward";
    if (!rewriteScalarDefinition(*columnInit, row) ||
        !insertAfter(*inner->body, output, *mirror)) {
        return false;
    }

    inner->metadata["lower"] = row;
    inner->metadata["symmetric_pair_domain"] = "upper";
    outer.metadata["symmetric_pair_domain"] = "upper_mirrored";
    outer.metadata["symmetric_pair_column"] = column;
    outer.metadata["symmetric_pair_output"] = output->address->name;
    outer.metadata["parallel_schedule"] = "cyclic";
    return true;
}

bool transformStatement(MirStmtPtr& statement,
                        const std::unordered_map<std::string, Type>& matrices) {
    if (!statement) return false;
    bool changed = transformLoop(*statement, matrices);
    if (changed) return true;
    changed |= transformStatement(statement->thenStmt, matrices);
    changed |= transformStatement(statement->elseStmt, matrices);
    changed |= transformStatement(statement->body, matrices);
    for (MirStmtPtr& child : statement->statements) {
        changed |= transformStatement(child, matrices);
    }
    return changed;
}

class SymmetricContractionPass final : public MirPass {
public:
    std::string name() const override { return "symmetric-contraction"; }

    bool run(MirModule& module) override {
        std::unordered_map<std::string, Type> matrices;
        for (const MirDecl& global : module.globals) {
            if (global.type.dims.size() == 2) {
                matrices[global.name] = global.type;
            }
        }
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= transformStatement(function.body, matrices);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(SymmetricContractionPass)

}  // namespace mc::mir_detail

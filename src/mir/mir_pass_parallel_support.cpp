#include "mir_pass_support.h"

namespace mc::mir_detail {

MirExprPtr makeCapturedValue(SourceLocation loc, const ParameterInfo& capture) {
    if (!capture.type.isArray()) return makeScalarLoad(loc, capture.name, capture.type);
    auto address = std::make_unique<MirAddress>();
    address->loc = loc;
    address->name = capture.name;
    address->type = capture.type;
    auto expr = std::make_unique<MirExpr>();
    expr->kind = MirExprKind::Address;
    expr->loc = loc;
    expr->type = capture.type;
    expr->address = std::move(address);
    return expr;
}

void collectParallelNamesExpr(const MirExpr* expr, std::set<std::string>& names) {
    if (!expr) return;
    if ((expr->kind == MirExprKind::Load || expr->kind == MirExprKind::Address) &&
        expr->address) {
        names.insert(expr->address->name);
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            collectParallelNamesExpr(index.get(), names);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        collectParallelNamesExpr(operand.get(), names);
    }
}

void collectParallelNamesStmt(const MirStmt& stmt, std::set<std::string>& names) {
    if (stmt.address) {
        names.insert(stmt.address->name);
        for (const MirExprPtr& index : stmt.address->indices) {
            collectParallelNamesExpr(index.get(), names);
        }
    }
    if (stmt.sourceAddress) names.insert(stmt.sourceAddress->name);
    if (stmt.coefficientAddress) names.insert(stmt.coefficientAddress->name);
    if (stmt.local.init && stmt.local.init->expr) {
        collectParallelNamesExpr(stmt.local.init->expr.get(), names);
    }
    collectParallelNamesExpr(stmt.expr.get(), names);
    collectParallelNamesExpr(stmt.secondaryExpr.get(), names);
    collectParallelNamesExpr(stmt.condition.get(), names);
    if (stmt.thenStmt) collectParallelNamesStmt(*stmt.thenStmt, names);
    if (stmt.elseStmt) collectParallelNamesStmt(*stmt.elseStmt, names);
    if (stmt.body) collectParallelNamesStmt(*stmt.body, names);
    for (const MirStmtPtr& child : stmt.statements) collectParallelNamesStmt(*child, names);
}

std::set<std::string> splitParallelNames(const std::string& text) {
    std::set<std::string> result;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t comma = text.find(',', start);
        std::string name = text.substr(start, comma == std::string::npos ? std::string::npos
                                                                         : comma - start);
        if (!name.empty()) result.insert(name);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return result;
}

void collectFunctionTypes(const MirStmt& stmt, std::unordered_map<std::string, Type>& types) {
    if (stmt.kind == MirStmtKind::Local) types[stmt.local.name] = stmt.local.type;
    if (stmt.address) types.emplace(stmt.address->name, stmt.address->type);
    if (stmt.thenStmt) collectFunctionTypes(*stmt.thenStmt, types);
    if (stmt.elseStmt) collectFunctionTypes(*stmt.elseStmt, types);
    if (stmt.body) collectFunctionTypes(*stmt.body, types);
    for (const MirStmtPtr& child : stmt.statements) collectFunctionTypes(*child, types);
}

MirStmtPtr makeUninitializedLocal(SourceLocation loc, const std::string& name,
                                  const Type& type) {
    auto local = std::make_unique<MirStmt>();
    local->kind = MirStmtKind::Local;
    local->loc = loc;
    local->local.loc = loc;
    local->local.name = name;
    local->local.type = type;
    return local;
}

std::int64_t parallelTripThreshold(const MirStmt& loop) {
    auto partition = loop.metadata.find("parallel_partition");
    if (partition != loop.metadata.end() &&
        partition->second == "affine_equal_length_slices") {
        return 32768;
    }
    if (loop.body && stmtContainsLoop(*loop.body)) return 2;
    std::function<std::size_t(const MirStmt&)> bulkWork =
        [&](const MirStmt& stmt) -> std::size_t {
        std::size_t work = 0;
        if (stmt.kind == MirStmtKind::VectorMulAdd ||
            stmt.kind == MirStmtKind::VectorFill ||
            stmt.kind == MirStmtKind::VectorAxpy ||
            stmt.kind == MirStmtKind::VectorDivAdd) {
            std::int64_t count =
                stmt.expr && isScalarConst(*stmt.expr) ? intValue(*stmt.expr) : 256;
            count = std::max<std::int64_t>(count, 1);
            std::int64_t lanes = 1;
            auto mode = stmt.metadata.find("mode");
            if (mode != stmt.metadata.end() &&
                mode->second == "conditional-dot-row-i32" &&
                !stmt.operands.empty() && isScalarConst(*stmt.operands.front())) {
                lanes = std::max<std::int64_t>(intValue(*stmt.operands.front()), 1);
            }
            count = std::min<std::int64_t>(count, 1000);
            lanes = std::min<std::int64_t>(lanes, 1000);
            work = static_cast<std::size_t>(
                std::min<std::int64_t>(count * lanes, 1000));
        }
        if (stmt.thenStmt) work += bulkWork(*stmt.thenStmt);
        if (stmt.elseStmt) work += bulkWork(*stmt.elseStmt);
        if (stmt.body) work += bulkWork(*stmt.body);
        for (const MirStmtPtr& child : stmt.statements) work += bulkWork(*child);
        return std::min<std::size_t>(work, 1000);
    };
    if (loop.body && bulkWork(*loop.body) >= 200) return 2;
    std::size_t cost = loop.body ? statementCost(*loop.body) : 0;
    if (cost >= 1000) return 2;
    if (cost >= 200) return 8;
    if (cost >= 40) return 64;
    return 4096;
}

}  // namespace mc::mir_detail

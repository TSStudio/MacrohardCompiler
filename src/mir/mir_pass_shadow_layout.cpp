#include "mir_pass_support.h"

#include <set>

namespace mc::mir_detail {
namespace {

struct ConcreteArrayArgument {
    std::string object;
    Type type;
    bool valid = false;
};

void collectCallsExpr(const MirExpr* expr, const std::string& callee,
                      std::vector<const MirExpr*>& calls) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Call && expr->callee == callee) {
        calls.push_back(expr);
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            collectCallsExpr(index.get(), callee, calls);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        collectCallsExpr(operand.get(), callee, calls);
    }
}

void collectCallsStmt(const MirStmt& stmt, const std::string& callee,
                      std::vector<const MirExpr*>& calls) {
    if (stmt.local.init) collectCallsExpr(stmt.local.init->expr.get(), callee, calls);
    if (stmt.address) {
        for (const MirExprPtr& index : stmt.address->indices) {
            collectCallsExpr(index.get(), callee, calls);
        }
    }
    collectCallsExpr(stmt.expr.get(), callee, calls);
    collectCallsExpr(stmt.secondaryExpr.get(), callee, calls);
    collectCallsExpr(stmt.condition.get(), callee, calls);
    if (stmt.thenStmt) collectCallsStmt(*stmt.thenStmt, callee, calls);
    if (stmt.elseStmt) collectCallsStmt(*stmt.elseStmt, callee, calls);
    if (stmt.body) collectCallsStmt(*stmt.body, callee, calls);
    for (const MirStmtPtr& child : stmt.statements) {
        collectCallsStmt(*child, callee, calls);
    }
}

const MirDecl* globalNamed(const MirModule& module, const std::string& name) {
    for (const MirDecl& global : module.globals) {
        if (global.name == name) return &global;
    }
    return nullptr;
}

ConcreteArrayArgument concreteArgument(
    const MirModule& module, const MirFunction& function,
    std::size_t parameterIndex, const std::vector<const MirExpr*>& calls) {
    ConcreteArrayArgument result;
    if (calls.empty()) return result;
    for (const MirExpr* call : calls) {
        if (call->operands.size() != function.params.size()) return {};
        const MirExpr* argument = call->operands[parameterIndex].get();
        if (argument->kind != MirExprKind::Address || !argument->address ||
            !argument->address->indices.empty()) {
            return {};
        }
        const MirDecl* global = globalNamed(module, argument->address->name);
        if (!global || global->type.scalar != ScalarKind::Int ||
            global->type.dims.size() != 2 || global->type.dims[0] <= 0 ||
            global->type.dims[1] <= 0) {
            return {};
        }
        for (std::size_t other = 0; other < call->operands.size(); ++other) {
            if (other == parameterIndex || !function.params[other].type.isArray()) continue;
            const MirExpr* alias = call->operands[other].get();
            if (alias->kind != MirExprKind::Address || !alias->address ||
                !alias->address->indices.empty() ||
                alias->address->name == argument->address->name) {
                return {};
            }
        }
        if (!result.object.empty() && result.object != global->name) return {};
        result.object = global->name;
        result.type = global->type;
    }
    result.valid = !result.object.empty();
    return result;
}

bool validateTargetExpr(const MirExpr& expr, const std::string& target) {
    if (expr.kind == MirExprKind::Call) return false;
    if (expr.address && expr.address->name == target) {
        if (expr.kind == MirExprKind::Address ||
            expr.address->indices.size() != 2 ||
            addressHasSideEffects(*expr.address)) {
            return false;
        }
    }
    if (expr.address) {
        for (const MirExprPtr& index : expr.address->indices) {
            if (!validateTargetExpr(*index, target)) return false;
        }
    }
    for (const MirExprPtr& operand : expr.operands) {
        if (!validateTargetExpr(*operand, target)) return false;
    }
    return true;
}

bool validateTargetStmt(const MirStmt& stmt, const std::string& target) {
    if (stmt.kind == MirStmtKind::VectorMulAdd ||
        stmt.kind == MirStmtKind::VectorFill ||
        stmt.kind == MirStmtKind::VectorDivAdd ||
        stmt.kind == MirStmtKind::ParallelFor) {
        return false;
    }
    if (stmt.kind == MirStmtKind::VectorAxpy &&
        (stmt.metadata.find("row_update_interchange") == stmt.metadata.end() ||
         !stmt.address || stmt.address->name != target ||
         stmt.address->indices.size() != 2 ||
         addressHasSideEffects(*stmt.address))) {
        return false;
    }
    if (stmt.address && stmt.address->name == target &&
        (stmt.address->indices.size() != 2 ||
         addressHasSideEffects(*stmt.address))) {
        return false;
    }
    for (const MirAddress* address :
         {stmt.sourceAddress.get(), stmt.coefficientAddress.get()}) {
        if (address && address->name == target &&
            (address->indices.size() != 2 || addressHasSideEffects(*address))) {
            return false;
        }
    }
    if (stmt.local.init && stmt.local.init->expr &&
        !validateTargetExpr(*stmt.local.init->expr, target)) {
        return false;
    }
    if (stmt.expr && !validateTargetExpr(*stmt.expr, target)) return false;
    if (stmt.secondaryExpr &&
        !validateTargetExpr(*stmt.secondaryExpr, target)) {
        return false;
    }
    if (stmt.condition && !validateTargetExpr(*stmt.condition, target)) return false;
    if (stmt.thenStmt && !validateTargetStmt(*stmt.thenStmt, target)) return false;
    if (stmt.elseStmt && !validateTargetStmt(*stmt.elseStmt, target)) return false;
    if (stmt.body && !validateTargetStmt(*stmt.body, target)) return false;
    for (const MirStmtPtr& child : stmt.statements) {
        if (!validateTargetStmt(*child, target)) return false;
    }
    return true;
}

struct StreamCounts {
    std::size_t contiguous = 0;
    std::size_t axisSwapped = 0;
};

struct HotLoop {
    MirStmt* loop = nullptr;
    std::string induction;
    bool deepSingleSwappedStream = false;
};

void countStreamsExpr(const MirExpr* expr, const std::string& target,
                      const std::string& induction, StreamCounts& counts) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load && expr->address &&
        expr->address->name == target && expr->address->indices.size() == 2) {
        std::int64_t coefficient = 0;
        std::int64_t offset = 0;
        bool first = affineInductionIndex(*expr->address->indices[0], induction,
                                          coefficient, offset) &&
                     coefficient == 1;
        bool second = affineInductionIndex(*expr->address->indices[1], induction,
                                           coefficient, offset) &&
                      coefficient == 1;
        if (!first && second) ++counts.contiguous;
        if (first && !second) ++counts.axisSwapped;
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            countStreamsExpr(index.get(), target, induction, counts);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        countStreamsExpr(operand.get(), target, induction, counts);
    }
}

void countStreamsStmt(const MirStmt& stmt, const std::string& target,
                      const std::string& induction, StreamCounts& counts,
                      bool descendLoops) {
    if (!descendLoops && stmt.kind == MirStmtKind::While) return;
    if (stmt.local.init) {
        countStreamsExpr(stmt.local.init->expr.get(), target, induction, counts);
    }
    countStreamsExpr(stmt.expr.get(), target, induction, counts);
    countStreamsExpr(stmt.secondaryExpr.get(), target, induction, counts);
    countStreamsExpr(stmt.condition.get(), target, induction, counts);
    if (stmt.thenStmt) countStreamsStmt(*stmt.thenStmt, target, induction, counts, false);
    if (stmt.elseStmt) countStreamsStmt(*stmt.elseStmt, target, induction, counts, false);
    if (stmt.body) countStreamsStmt(*stmt.body, target, induction, counts, false);
    for (const MirStmtPtr& child : stmt.statements) {
        countStreamsStmt(*child, target, induction, counts, false);
    }
}

void findHotLoops(MirStmt& stmt, const std::string& target,
                  std::vector<HotLoop>& loops,
                  std::size_t enclosingLoops = 0) {
    if (stmt.kind == MirStmtKind::While && stmt.body) {
        auto induction = stmt.metadata.find("induction");
        if (induction != stmt.metadata.end() && !induction->second.empty()) {
            StreamCounts counts;
            countStreamsStmt(*stmt.body, target, induction->second, counts, false);
            if (counts.contiguous != 0 && counts.axisSwapped >= 2) {
                loops.push_back({&stmt, induction->second, false});
            } else if (counts.contiguous != 0 && counts.axisSwapped == 1 &&
                       enclosingLoops >= 2) {
                loops.push_back({&stmt, induction->second, true});
            }
        }
    }
    std::size_t nestedLoops =
        enclosingLoops + (stmt.kind == MirStmtKind::While ? 1 : 0);
    if (stmt.thenStmt) {
        findHotLoops(*stmt.thenStmt, target, loops, nestedLoops);
    }
    if (stmt.elseStmt) {
        findHotLoops(*stmt.elseStmt, target, loops, nestedLoops);
    }
    if (stmt.body) findHotLoops(*stmt.body, target, loops, nestedLoops);
    for (MirStmtPtr& child : stmt.statements) {
        findHotLoops(*child, target, loops, nestedLoops);
    }
}

void rewriteStreamExpr(MirExpr* expr, const std::string& target,
                       const std::string& shadow,
                       const std::string& induction) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Load && expr->address &&
        expr->address->name == target && expr->address->indices.size() == 2) {
        std::int64_t coefficient = 0;
        std::int64_t offset = 0;
        bool first = affineInductionIndex(*expr->address->indices[0], induction,
                                          coefficient, offset) &&
                     coefficient == 1;
        bool second = affineInductionIndex(*expr->address->indices[1], induction,
                                           coefficient, offset) &&
                      coefficient == 1;
        if (first && !second) {
            expr->address->name = shadow;
            std::swap(expr->address->indices[0], expr->address->indices[1]);
            expr->metadata["axis_swapped_shadow"] = "unit-stride-read";
        }
    }
    if (expr->address) {
        for (MirExprPtr& index : expr->address->indices) {
            rewriteStreamExpr(index.get(), target, shadow, induction);
        }
    }
    for (MirExprPtr& operand : expr->operands) {
        rewriteStreamExpr(operand.get(), target, shadow, induction);
    }
}

void rewriteLoopStreams(MirStmt& stmt, const std::string& target,
                        const std::string& shadow,
                        const std::string& induction) {
    if (stmt.local.init) {
        rewriteStreamExpr(stmt.local.init->expr.get(), target, shadow, induction);
    }
    rewriteStreamExpr(stmt.expr.get(), target, shadow, induction);
    rewriteStreamExpr(stmt.secondaryExpr.get(), target, shadow, induction);
    rewriteStreamExpr(stmt.condition.get(), target, shadow, induction);
    if (stmt.thenStmt) rewriteLoopStreams(*stmt.thenStmt, target, shadow, induction);
    if (stmt.elseStmt) rewriteLoopStreams(*stmt.elseStmt, target, shadow, induction);
    if (stmt.body && stmt.kind != MirStmtKind::While) {
        rewriteLoopStreams(*stmt.body, target, shadow, induction);
    }
    for (MirStmtPtr& child : stmt.statements) {
        if (child->kind != MirStmtKind::While) {
            rewriteLoopStreams(*child, target, shadow, induction);
        }
    }
}

MirStmtPtr makeLocal(SourceLocation loc, const std::string& name,
                     std::int64_t value) {
    auto local = std::make_unique<MirStmt>();
    local->kind = MirStmtKind::Local;
    local->loc = loc;
    local->local.loc = loc;
    local->local.name = name;
    local->local.type = Type::intType();
    local->local.init = std::make_unique<MirInit>();
    local->local.init->kind = MirInitKind::Expr;
    local->local.init->loc = loc;
    local->local.init->expr = makeIntConst(loc, value);
    return local;
}

std::unique_ptr<MirAddress> matrixAddress(SourceLocation loc,
                                          const std::string& name,
                                          MirExprPtr first, MirExprPtr second) {
    auto address = std::make_unique<MirAddress>();
    address->loc = loc;
    address->name = name;
    address->type = Type::intType();
    address->indices.push_back(std::move(first));
    address->indices.push_back(std::move(second));
    return address;
}

MirStmtPtr makeShadowInitialization(SourceLocation loc,
                                    const std::string& target,
                                    const std::string& shadow,
                                    std::int64_t rows,
                                    std::int64_t columns,
                                    const std::string& row,
                                    const std::string& column) {
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    block->statements.push_back(makeLocal(loc, row, 0));

    auto outer = std::make_unique<MirStmt>();
    outer->kind = MirStmtKind::While;
    outer->loc = loc;
    outer->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, row, Type::intType()),
        makeIntConst(loc, rows));
    outer->body = std::make_unique<MirStmt>();
    outer->body->kind = MirStmtKind::Block;
    outer->body->loc = loc;
    outer->body->statements.push_back(makeLocal(loc, column, 0));

    auto inner = std::make_unique<MirStmt>();
    inner->kind = MirStmtKind::While;
    inner->loc = loc;
    inner->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, column, Type::intType()),
        makeIntConst(loc, columns));
    inner->body = std::make_unique<MirStmt>();
    inner->body->kind = MirStmtKind::Block;
    inner->body->loc = loc;
    auto copy = std::make_unique<MirStmt>();
    copy->kind = MirStmtKind::Store;
    copy->loc = loc;
    copy->address = matrixAddress(
        loc, shadow, makeScalarLoad(loc, column, Type::intType()),
        makeScalarLoad(loc, row, Type::intType()));
    copy->expr = std::make_unique<MirExpr>();
    copy->expr->kind = MirExprKind::Load;
    copy->expr->loc = loc;
    copy->expr->type = Type::intType();
    copy->expr->address = matrixAddress(
        loc, target, makeScalarLoad(loc, row, Type::intType()),
        makeScalarLoad(loc, column, Type::intType()));
    inner->body->statements.push_back(std::move(copy));
    inner->body->statements.push_back(makeScalarStore(
        loc, column, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, column, Type::intType()),
                       makeIntConst(loc, 1))));
    inner->metadata["axis_swapped_shadow"] = "initialization-inner";
    outer->body->statements.push_back(std::move(inner));
    outer->body->statements.push_back(makeScalarStore(
        loc, row, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, row, Type::intType()),
                       makeIntConst(loc, 1))));
    outer->metadata["axis_swapped_shadow"] = "initialization-outer";
    block->statements.push_back(std::move(outer));
    block->metadata["axis_swapped_shadow"] = "coherent-copy";
    return block;
}

MirStmt* findRowUpdateVector(MirStmt& stmt, const std::string& target,
                             std::size_t& matches) {
    MirStmt* result = nullptr;
    if (stmt.kind == MirStmtKind::VectorAxpy && stmt.address &&
        stmt.address->name == target && stmt.address->indices.size() == 2 &&
        stmt.expr &&
        stmt.metadata.find("row_update_interchange") != stmt.metadata.end()) {
        ++matches;
        result = &stmt;
    }
    auto inspect = [&](MirStmtPtr& child) {
        if (!child) return;
        MirStmt* nested = findRowUpdateVector(*child, target, matches);
        if (nested) result = nested;
    };
    inspect(stmt.thenStmt);
    inspect(stmt.elseStmt);
    inspect(stmt.body);
    for (MirStmtPtr& child : stmt.statements) inspect(child);
    return result;
}

MirStmtPtr makeShadowRowSynchronization(SourceLocation loc,
                                        const MirStmt& vector,
                                        const std::string& target,
                                        const std::string& shadow,
                                        const std::string& induction) {
    auto block = std::make_unique<MirStmt>();
    block->kind = MirStmtKind::Block;
    block->loc = loc;
    block->statements.push_back(makeLocal(loc, induction, 0));

    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, induction, Type::intType()),
        cloneMirExpr(*vector.expr));
    loop->body = std::make_unique<MirStmt>();
    loop->body->kind = MirStmtKind::Block;
    loop->body->loc = loc;

    MirExprPtr first = cloneMirExpr(*vector.address->indices[0]);
    MirExprPtr second = makeBinaryExpr(
        loc, "+", cloneMirExpr(*vector.address->indices[1]),
        makeScalarLoad(loc, induction, Type::intType()));
    auto copy = std::make_unique<MirStmt>();
    copy->kind = MirStmtKind::Store;
    copy->loc = loc;
    copy->address = matrixAddress(loc, shadow, cloneMirExpr(*second),
                                  cloneMirExpr(*first));
    copy->expr = std::make_unique<MirExpr>();
    copy->expr->kind = MirExprKind::Load;
    copy->expr->loc = loc;
    copy->expr->type = Type::intType();
    copy->expr->address =
        matrixAddress(loc, target, std::move(first), std::move(second));
    loop->body->statements.push_back(std::move(copy));
    loop->body->statements.push_back(makeScalarStore(
        loc, induction, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, induction, Type::intType()),
                       makeIntConst(loc, 1))));
    loop->metadata["axis_swapped_shadow"] = "row-update-final-sync";
    block->statements.push_back(std::move(loop));
    block->metadata["axis_swapped_shadow"] = "row-update-final-sync";
    return block;
}

bool mirrorStores(MirStmtPtr& stmt, const std::string& target,
                  const std::string& shadow, std::size_t& nextTemporary) {
    if (!stmt) return false;
    if (stmt->kind == MirStmtKind::Store &&
        stmt->metadata.find("axis_shadow_coherence") != stmt->metadata.end() &&
        stmt->metadata.at("axis_shadow_coherence") ==
            "outside-proven-read-domain") {
        return false;
    }
    if (stmt->kind == MirStmtKind::Store && stmt->address &&
        stmt->address->name == target && stmt->address->indices.size() == 2 &&
        stmt->expr) {
        SourceLocation loc = stmt->loc;
        std::string temporary =
            "__mc_shadow_value_" + std::to_string(nextTemporary++);
        auto replacement = std::make_unique<MirStmt>();
        replacement->kind = MirStmtKind::Block;
        replacement->loc = loc;

        auto local = std::make_unique<MirStmt>();
        local->kind = MirStmtKind::Local;
        local->loc = loc;
        local->local.loc = loc;
        local->local.name = temporary;
        local->local.type = Type::intType();
        local->local.init = std::make_unique<MirInit>();
        local->local.init->kind = MirInitKind::Expr;
        local->local.init->loc = loc;
        local->local.init->expr = std::move(stmt->expr);
        replacement->statements.push_back(std::move(local));

        MirStmtPtr original = std::move(stmt);
        original->expr = makeScalarLoad(loc, temporary, Type::intType());
        auto mirror = std::make_unique<MirStmt>();
        mirror->kind = MirStmtKind::Store;
        mirror->loc = loc;
        mirror->address = matrixAddress(
            loc, shadow, cloneMirExpr(*original->address->indices[1]),
            cloneMirExpr(*original->address->indices[0]));
        mirror->expr = makeScalarLoad(loc, temporary, Type::intType());
        replacement->statements.push_back(std::move(original));
        replacement->statements.push_back(std::move(mirror));
        replacement->metadata["axis_swapped_shadow"] = "mirrored-store";
        stmt = std::move(replacement);
        return true;
    }
    bool changed = false;
    changed |= mirrorStores(stmt->thenStmt, target, shadow, nextTemporary);
    changed |= mirrorStores(stmt->elseStmt, target, shadow, nextTemporary);
    changed |= mirrorStores(stmt->body, target, shadow, nextTemporary);
    for (MirStmtPtr& child : stmt->statements) {
        changed |= mirrorStores(child, target, shadow, nextTemporary);
    }
    auto rowUpdate = stmt->metadata.find("row_update_interchange");
    if (stmt->kind == MirStmtKind::Block &&
        rowUpdate != stmt->metadata.end() && rowUpdate->second == "k_outer") {
        std::size_t matches = 0;
        MirStmt* vector = findRowUpdateVector(*stmt, target, matches);
        if (matches == 1 && vector) {
            std::string induction =
                "__mc_shadow_sync_" + std::to_string(nextTemporary++);
            stmt->statements.push_back(makeShadowRowSynchronization(
                stmt->loc, *vector, target, shadow, induction));
            changed = true;
        }
    }
    return changed;
}

std::string uniqueName(const MirModule& module, const std::string& base) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& function : module.functions) names.insert(function.name);
    if (names.count(base) == 0) return base;
    for (std::size_t suffix = 1;; ++suffix) {
        std::string candidate = base + "_" + std::to_string(suffix);
        if (names.count(candidate) == 0) return candidate;
    }
}

bool transformParameter(MirModule& module, MirFunction& function,
                        std::size_t parameterIndex,
                        const ConcreteArrayArgument& concrete) {
    const std::string& target = function.params[parameterIndex].name;
    if (!function.body || !validateTargetStmt(*function.body, target)) return false;
    std::vector<HotLoop> hotLoops;
    findHotLoops(*function.body, target, hotLoops);
    std::int64_t elements = concrete.type.dims[0] * concrete.type.dims[1];
    if (hotLoops.empty() || elements < 65536 || elements > 16777216) return false;
    hotLoops.erase(
        std::remove_if(
            hotLoops.begin(), hotLoops.end(), [&](const HotLoop& hotLoop) {
                return hotLoop.deepSingleSwappedStream &&
                       (concrete.type.dims[0] < 256 ||
                        concrete.type.dims[1] < 256);
            }),
        hotLoops.end());
    if (hotLoops.empty()) return false;

    std::string shadow = uniqueName(module, "__mc_axis_shadow_" + function.name);
    bool usedDeepSingleStream = false;
    for (const HotLoop& hotLoop : hotLoops) {
        rewriteLoopStreams(*hotLoop.loop->body, target, shadow,
                           hotLoop.induction);
        hotLoop.loop->metadata["axis_swapped_shadow"] =
            hotLoop.deepSingleSwappedStream
                ? "deep-single-strided-reduction"
                : "affine-unit-stride-version";
        usedDeepSingleStream |= hotLoop.deepSingleSwappedStream;
    }
    std::size_t nextTemporary = 0;
    if (!mirrorStores(function.body, target, shadow, nextTemporary)) return false;

    MirDecl global;
    global.loc = function.loc;
    global.name = shadow;
    global.type = concrete.type;
    std::swap(global.type.dims[0], global.type.dims[1]);
    global.metadata["axis_swapped_shadow"] = "coherent-private-layout";
    module.globals.push_back(std::move(global));

    std::set<std::string> declared;
    collectDeclaredNames(*function.body, declared);
    std::string row = "__mc_shadow_row";
    while (declared.count(row) != 0) row += "_";
    declared.insert(row);
    std::string column = "__mc_shadow_column";
    while (declared.count(column) != 0) column += "_";
    MirStmtPtr initialization;
    if (function.metadata.find("axis_shadow_initialization") ==
            function.metadata.end() ||
        function.metadata.at("axis_shadow_initialization") !=
            "write-dominated-triangular-domain") {
        initialization = makeShadowInitialization(
            function.loc, target, shadow, concrete.type.dims[0],
            concrete.type.dims[1], row, column);
    }
    if (function.body->kind != MirStmtKind::Block) {
        auto body = std::make_unique<MirStmt>();
        body->kind = MirStmtKind::Block;
        body->loc = function.loc;
        body->statements.push_back(std::move(function.body));
        function.body = std::move(body);
    }
    if (initialization) {
        function.body->statements.insert(function.body->statements.begin(),
                                         std::move(initialization));
    }
    function.metadata["axis_swapped_shadow"] =
        "closed-world-coherent-affine-layout";
    function.metadata["axis_swapped_shadow_object"] = concrete.object;
    if (usedDeepSingleStream) {
        function.metadata["axis_swapped_shadow_profitability"] =
            "two-enclosing-loops-large-matrix";
    }
    return true;
}

class AxisSwappedShadowPass final : public MirPass {
public:
    std::string name() const override { return "axis-swapped-shadow"; }

    bool run(MirModule& module) override {
        bool changed = false;
        std::size_t originalFunctions = module.functions.size();
        for (std::size_t index = 0; index < originalFunctions; ++index) {
            MirFunction& function = module.functions[index];
            if (!function.body || function.metadata.count("axis_swapped_shadow") != 0) {
                continue;
            }
            std::vector<const MirExpr*> calls;
            for (const MirFunction& caller : module.functions) {
                if (caller.body) collectCallsStmt(*caller.body, function.name, calls);
            }
            for (std::size_t parameter = 0; parameter < function.params.size();
                 ++parameter) {
                if (!function.params[parameter].type.isArray() ||
                    function.params[parameter].type.dims.size() != 2) {
                    continue;
                }
                ConcreteArrayArgument concrete =
                    concreteArgument(module, function, parameter, calls);
                if (!concrete.valid) continue;
                if (transformParameter(module, function, parameter, concrete)) {
                    changed = true;
                    break;
                }
            }
        }
        return changed;
    }
};

}  // namespace

std::unique_ptr<MirPass> createAxisSwappedShadowPass() {
    return std::make_unique<AxisSwappedShadowPass>();
}

}  // namespace mc::mir_detail

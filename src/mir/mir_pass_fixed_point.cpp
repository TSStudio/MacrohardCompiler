#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

struct FunctionEffects {
    bool valid = true;
    bool containsLoop = false;
    std::set<std::string> reads;
    std::set<std::string> writes;
    std::set<std::string> calls;
};

// Runtime fixed-point versioning materializes snapshots in the current stack
// frame.  Bound that extra frame space directly in bytes instead of tying the
// matcher to an input-shaped element count.
constexpr std::size_t kA53FixedPointSnapshotBudgetBytes = 1U << 20;
constexpr std::size_t kI32StorageBytes = 4;

class EffectAnalyzer {
public:
    explicit EffectAnalyzer(const MirModule& module) {
        for (const MirDecl& global : module.globals) globals_.insert(global.name);
        for (const MirFunction& function : module.functions) {
            functions_[function.name] = &function;
        }
    }

    const FunctionEffects& summary(const std::string& name) {
        auto ready = summaries_.find(name);
        if (ready != summaries_.end()) return ready->second;
        if (visiting_.find(name) != visiting_.end()) return invalid_;
        auto function = functions_.find(name);
        if (function == functions_.end()) return invalid_;

        visiting_.insert(name);
        FunctionEffects result = directEffects(*function->second);
        for (const std::string& callee : result.calls) {
            const FunctionEffects& child = summary(callee);
            if (!child.valid) {
                result.valid = false;
                break;
            }
            result.containsLoop |= child.containsLoop;
            result.reads.insert(child.reads.begin(), child.reads.end());
            result.writes.insert(child.writes.begin(), child.writes.end());
        }
        visiting_.erase(name);
        return summaries_.emplace(name, std::move(result)).first->second;
    }

    bool isUserFunction(const std::string& name) const {
        return functions_.find(name) != functions_.end();
    }

private:
    void scanExpr(const MirExpr* expr, const std::set<std::string>& locals,
                  FunctionEffects& effects) const {
        if (!expr) return;
        if (expr->kind == MirExprKind::Call) effects.calls.insert(expr->callee);
        if (expr->address) {
            if (expr->kind == MirExprKind::Load &&
                globals_.find(expr->address->name) != globals_.end() &&
                locals.find(expr->address->name) == locals.end()) {
                effects.reads.insert(expr->address->name);
            }
            for (const MirExprPtr& index : expr->address->indices) {
                scanExpr(index.get(), locals, effects);
            }
        }
        for (const MirExprPtr& operand : expr->operands) {
            scanExpr(operand.get(), locals, effects);
        }
    }

    void scanInit(const MirInit* init, const std::set<std::string>& locals,
                  FunctionEffects& effects) const {
        if (!init) return;
        scanExpr(init->expr.get(), locals, effects);
        for (const MirInitPtr& child : init->children) {
            scanInit(child.get(), locals, effects);
        }
    }

    void scanStmt(const MirStmt& stmt, const std::set<std::string>& locals,
                  FunctionEffects& effects) const {
        scanInit(stmt.local.init.get(), locals, effects);
        scanExpr(stmt.expr.get(), locals, effects);
        scanExpr(stmt.secondaryExpr.get(), locals, effects);
        scanExpr(stmt.condition.get(), locals, effects);
        for (const MirExprPtr& operand : stmt.operands) {
            scanExpr(operand.get(), locals, effects);
        }
        if (stmt.address) {
            if (stmt.kind == MirStmtKind::Store &&
                globals_.find(stmt.address->name) != globals_.end() &&
                locals.find(stmt.address->name) == locals.end()) {
                effects.writes.insert(stmt.address->name);
            }
            for (const MirExprPtr& index : stmt.address->indices) {
                scanExpr(index.get(), locals, effects);
            }
        }
        if (stmt.kind == MirStmtKind::While || stmt.kind == MirStmtKind::ParallelFor) {
            effects.containsLoop = true;
        }
        if (stmt.kind == MirStmtKind::ParallelFor || stmt.kind == MirStmtKind::VectorMulAdd ||
            stmt.kind == MirStmtKind::VectorFill || stmt.kind == MirStmtKind::VectorAxpy ||
            stmt.kind == MirStmtKind::VectorDivAdd) {
            effects.valid = false;
        }
        if (stmt.thenStmt) scanStmt(*stmt.thenStmt, locals, effects);
        if (stmt.elseStmt) scanStmt(*stmt.elseStmt, locals, effects);
        if (stmt.body) scanStmt(*stmt.body, locals, effects);
        for (const MirStmtPtr& child : stmt.statements) {
            scanStmt(*child, locals, effects);
        }
    }

    FunctionEffects directEffects(const MirFunction& function) const {
        FunctionEffects result;
        std::set<std::string> locals;
        for (const ParameterInfo& parameter : function.params) {
            locals.insert(parameter.name);
            if (parameter.type.isArray()) result.valid = false;
        }
        if (function.body) {
            std::set<std::string> declared;
            collectDeclaredNames(*function.body, declared);
            if (std::any_of(declared.begin(), declared.end(),
                            [&](const std::string& name) {
                                return globals_.count(name) != 0;
                            })) {
                result.valid = false;
                return result;
            }
            locals.insert(declared.begin(), declared.end());
            scanStmt(*function.body, locals, result);
        }
        for (const std::string& callee : result.calls) {
            if (!isUserFunction(callee)) result.valid = false;
        }
        return result;
    }

    std::set<std::string> globals_;
    std::unordered_map<std::string, const MirFunction*> functions_;
    std::unordered_map<std::string, FunctionEffects> summaries_;
    std::set<std::string> visiting_;
    FunctionEffects invalid_ = [] {
        FunctionEffects result;
        result.valid = false;
        return result;
    }();
};

MirExprPtr indexedLoad(SourceLocation loc, const std::string& name,
                       const Type& elementType, MirExprPtr index) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Load;
    result->loc = loc;
    result->type = elementType;
    result->address = std::make_unique<MirAddress>();
    result->address->loc = loc;
    result->address->name = name;
    result->address->type = elementType;
    result->address->indices.push_back(std::move(index));
    return result;
}

MirStmtPtr indexedStore(SourceLocation loc, const std::string& name,
                        const Type& elementType, MirExprPtr index, MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Store;
    result->loc = loc;
    result->address = std::make_unique<MirAddress>();
    result->address->loc = loc;
    result->address->name = name;
    result->address->type = elementType;
    result->address->indices.push_back(std::move(index));
    result->expr = std::move(value);
    return result;
}

MirStmtPtr makeBlock(SourceLocation loc) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Block;
    result->loc = loc;
    return result;
}

MirStmtPtr makeLocal(SourceLocation loc, const std::string& name, const Type& type,
                     MirExprPtr value = nullptr) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Local;
    result->loc = loc;
    result->local.loc = loc;
    result->local.name = name;
    result->local.type = type;
    if (value) {
        result->local.init = std::make_unique<MirInit>();
        result->local.init->kind = MirInitKind::Expr;
        result->local.init->loc = loc;
        result->local.init->expr = std::move(value);
    }
    return result;
}

std::string freshName(std::set<std::string>& names, const std::string& base) {
    std::string result = base;
    while (names.find(result) != names.end()) result += '_';
    names.insert(result);
    return result;
}

bool conditionHolds(std::int64_t value, std::int64_t bound, const std::string& op) {
    if (op == "<") return value < bound;
    if (op == "<=") return value <= bound;
    if (op == ">") return value > bound;
    if (op == ">=") return value >= bound;
    return false;
}

std::int64_t constantTripCount(const MirStmt& loop) {
    std::int64_t lower = 0;
    std::int64_t upper = 0;
    std::int64_t step = 0;
    if (loop.metadata.find("canonical") == loop.metadata.end() ||
        loop.metadata.find("lower") == loop.metadata.end() ||
        loop.metadata.find("upper") == loop.metadata.end() ||
        loop.metadata.find("step") == loop.metadata.end() ||
        loop.metadata.find("bound_op") == loop.metadata.end() ||
        loop.metadata.at("canonical") != "true" ||
        !parseExactInt(loop.metadata.at("lower"), lower) ||
        !parseExactInt(loop.metadata.at("upper"), upper) ||
        !parseExactInt(loop.metadata.at("step"), step) || step == 0) {
        return -1;
    }
    const std::string& op = loop.metadata.at("bound_op");
    if (!conditionHolds(lower, upper, op)) return 0;
    if ((step > 0 && (op == ">" || op == ">=")) ||
        (step < 0 && (op == "<" || op == "<="))) {
        return -1;
    }
    const __int128 distance = step > 0
                                  ? static_cast<__int128>(upper) - lower
                                  : static_cast<__int128>(lower) - upper;
    const __int128 magnitude = step > 0 ? static_cast<__int128>(step)
                                        : -static_cast<__int128>(step);
    if (distance < 0 || magnitude <= 0) return -1;
    const __int128 trips = op == "<" || op == ">"
                               ? (distance + magnitude - 1) / magnitude
                               : distance / magnitude + 1;
    if (trips > std::numeric_limits<std::int64_t>::max()) return -1;
    return static_cast<std::int64_t>(trips);
}

bool gatherCalls(const MirExpr* expr, std::set<std::string>& calls) {
    if (!expr) return true;
    if (expr->kind == MirExprKind::Call) calls.insert(expr->callee);
    for (const MirExprPtr& operand : expr->operands) gatherCalls(operand.get(), calls);
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            gatherCalls(index.get(), calls);
        }
    }
    return true;
}

void gatherCalls(const MirStmt& stmt, std::set<std::string>& calls) {
    gatherCalls(stmt.expr.get(), calls);
    gatherCalls(stmt.secondaryExpr.get(), calls);
    gatherCalls(stmt.condition.get(), calls);
    if (stmt.local.init) {
        std::function<void(const MirInit&)> visitInit = [&](const MirInit& init) {
            gatherCalls(init.expr.get(), calls);
            for (const MirInitPtr& child : init.children) visitInit(*child);
        };
        visitInit(*stmt.local.init);
    }
    if (stmt.thenStmt) gatherCalls(*stmt.thenStmt, calls);
    if (stmt.elseStmt) gatherCalls(*stmt.elseStmt, calls);
    if (stmt.body) gatherCalls(*stmt.body, calls);
    for (const MirStmtPtr& child : stmt.statements) gatherCalls(*child, calls);
}

bool matchInductionUpdate(const MirStmt& update, const std::string& induction,
                          const std::string& step) {
    std::string actual;
    return update.kind == MirStmtKind::Store &&
           isScalarAddressOf(update.address.get(), induction) &&
           matchStepExpr(update.expr.get(), induction, actual) && actual == step;
}

bool staticallyOverwritesState(const std::vector<MirStmtPtr>& core,
                               const std::set<std::string>& persistent) {
    std::set<std::string> assigned;
    for (const MirStmtPtr& stmt : core) {
        if (stmt->kind != MirStmtKind::Store || !stmt->address ||
            !stmt->address->indices.empty() || !stmt->expr || exprHasCall(*stmt->expr)) {
            return false;
        }
        std::set<std::string> reads;
        collectExprReads(*stmt->expr, reads);
        for (const std::string& name : reads) {
            if (persistent.find(name) != persistent.end() &&
                assigned.find(name) == assigned.end()) {
                return false;
            }
        }
        assigned.insert(stmt->address->name);
    }
    return std::includes(assigned.begin(), assigned.end(),
                         persistent.begin(), persistent.end());
}

std::size_t arrayElements(const Type& type) {
    std::size_t result = 1;
    for (std::int64_t dimension : type.dims) {
        if (dimension <= 0 ||
            result > std::numeric_limits<std::size_t>::max() /
                         static_cast<std::size_t>(dimension)) {
            return 0;
        }
        result *= static_cast<std::size_t>(dimension);
    }
    return result;
}

MirStmtPtr makeArrayCopy(SourceLocation loc, const std::string& destination,
                         const std::string& source, const Type& type,
                         std::set<std::string>& names) {
    const std::string index = freshName(names, "__fixed_point_copy_index");
    MirStmtPtr block = makeBlock(loc);
    block->statements.push_back(makeLocal(loc, index, Type::intType(), makeIntConst(loc, 0)));
    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->metadata["fixed_point_support"] = "copy";
    loop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, index, Type::intType()),
        makeIntConst(loc, static_cast<std::int64_t>(arrayElements(type))));
    loop->body = makeBlock(loc);
    Type element = Type{type.scalar, {}};
    loop->body->statements.push_back(indexedStore(
        loc, destination, element, makeScalarLoad(loc, index, Type::intType()),
        indexedLoad(loc, source, element, makeScalarLoad(loc, index, Type::intType()))));
    loop->body->statements.push_back(makeScalarStore(
        loc, index, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, index, Type::intType()),
                       makeIntConst(loc, 1))));
    block->statements.push_back(std::move(loop));
    return block;
}

MirStmtPtr makeArrayCompare(SourceLocation loc, const std::string& current,
                            const std::string& snapshot, const Type& type,
                            const std::string& equal, std::set<std::string>& names) {
    const std::string index = freshName(names, "__fixed_point_compare_index");
    MirStmtPtr block = makeBlock(loc);
    block->statements.push_back(makeLocal(loc, index, Type::intType(), makeIntConst(loc, 0)));
    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->metadata["fixed_point_support"] = "compare";
    loop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, index, Type::intType()),
        makeIntConst(loc, static_cast<std::int64_t>(arrayElements(type))));
    loop->body = makeBlock(loc);
    Type element = Type{type.scalar, {}};
    auto different = makeBinaryExpr(
        loc, "!=",
        indexedLoad(loc, current, element, makeScalarLoad(loc, index, Type::intType())),
        indexedLoad(loc, snapshot, element, makeScalarLoad(loc, index, Type::intType())));
    auto mismatch = std::make_unique<MirStmt>();
    mismatch->kind = MirStmtKind::If;
    mismatch->loc = loc;
    mismatch->condition = std::move(different);
    mismatch->thenStmt = makeScalarStore(loc, equal, Type::intType(), makeIntConst(loc, 0));
    loop->body->statements.push_back(std::move(mismatch));
    loop->body->statements.push_back(makeScalarStore(
        loc, index, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, index, Type::intType()),
                       makeIntConst(loc, 1))));
    block->statements.push_back(std::move(loop));
    return block;
}

bool collapseLoop(MirStmtPtr& loop, const std::set<std::string>& liveAfter,
                  const std::unordered_map<std::string, Type>& types,
                  EffectAnalyzer& effects, std::set<std::string>& names) {
    if (!loop || loop->kind != MirStmtKind::While || !loop->body ||
        loop->body->kind != MirStmtKind::Block ||
        loop->metadata["fixed_point_versioned"] == "true") {
        return false;
    }
    const std::int64_t trips = constantTripCount(*loop);  //trip count: the number of times the loop will execute
    const std::string induction = loop->metadata["induction"];
    const std::string step = loop->metadata["step"];
    if (trips < 1 || induction.empty() ||
        liveAfter.find(induction) != liveAfter.end() ||
        loop->body->statements.size() < 2 ||
        !matchInductionUpdate(*loop->body->statements.back(), induction, step) ||
        stmtHasEscapingLoopControl(*loop->body)) {
        return false;
    }

    std::vector<MirStmtPtr> core;
    for (std::size_t i = 0; i + 1 < loop->body->statements.size(); ++i) {
        core.push_back(cloneMirStmt(*loop->body->statements[i]));
    }
    MirStmt coreBlock;
    coreBlock.kind = MirStmtKind::Block;
    for (const MirStmtPtr& stmt : core) coreBlock.statements.push_back(cloneMirStmt(*stmt));
    std::set<std::string> declared;
    collectDeclaredNames(coreBlock, declared);
    if (!declared.empty()) return false;

    std::set<std::string> reads;
    std::set<std::string> persistent;
    collectStmtReadsWrites(coreBlock, reads, persistent);
    if (reads.find(induction) != reads.end()) return false;
    persistent.erase(induction);
    std::set<std::string> calls;
    gatherCalls(coreBlock, calls);
    bool expensiveCall = false;
    for (const std::string& callee : calls) {
        if (!effects.isUserFunction(callee)) return false;
        const FunctionEffects& summary = effects.summary(callee);
        if (!summary.valid) return false;
        persistent.insert(summary.writes.begin(), summary.writes.end());
        expensiveCall |= summary.containsLoop;
    }
    if (persistent.empty()) return false;

    if (staticallyOverwritesState(core, persistent)) {
        MirStmtPtr once = cloneMirStmt(*loop->body);
        once->metadata["fixed_point_collapsed"] = "static";
        loop = std::move(once);
        return true;
    }
    if (trips < 16 || calls.empty() || !expensiveCall) return false;

    std::vector<std::pair<std::string, Type>> scalars;
    std::vector<std::pair<std::string, Type>> arrays;
    std::size_t snapshotBytes = 0;
    for (const std::string& name : persistent) {
        auto type = types.find(name);
        if (type == types.end() || type->second.scalar != ScalarKind::Int ||
            type->second.vectorLanes != 1) {
            return false;
        }
        if (type->second.isScalar()) {
            scalars.push_back(*type);
        } else {
            if (type->second.dims.size() != 1) return false;
            const std::size_t elements = arrayElements(type->second);
            if (elements == 0 ||
                elements > kA53FixedPointSnapshotBudgetBytes / kI32StorageBytes) {
                return false;
            }
            const std::size_t bytes = elements * kI32StorageBytes;
            if (snapshotBytes > kA53FixedPointSnapshotBudgetBytes - bytes) {
                return false;
            }
            snapshotBytes += bytes;
            arrays.push_back(*type);
        }
    }
    if (arrays.empty()) return false;

    MirStmtPtr replacement = makeBlock(loop->loc);
    replacement->metadata["fixed_point_collapsed"] = "runtime";
    replacement->metadata["fixed_point_snapshot_bytes"] =
        std::to_string(snapshotBytes);
    replacement->metadata["fixed_point_snapshot_budget_bytes"] =
        std::to_string(kA53FixedPointSnapshotBudgetBytes);
    replacement->statements.push_back(cloneMirStmt(*loop->body));
    std::vector<std::pair<std::string, std::string>> snapshots;
    for (const auto& [name, type] : scalars) {
        const std::string snapshot = freshName(names, "__fixed_point_" + name);
        snapshots.push_back({name, snapshot});
        replacement->statements.push_back(
            makeLocal(loop->loc, snapshot, type, makeScalarLoad(loop->loc, name, type)));
    }
    for (const auto& [name, type] : arrays) {
        const std::string snapshot = freshName(names, "__fixed_point_" + name);
        snapshots.push_back({name, snapshot});
        replacement->statements.push_back(makeLocal(loop->loc, snapshot, type));
        replacement->statements.push_back(
            makeArrayCopy(loop->loc, snapshot, name, type, names));
    }
    replacement->statements.push_back(cloneMirStmt(*loop->body));
    const std::string equal = freshName(names, "__fixed_point_equal");
    replacement->statements.push_back(
        makeLocal(loop->loc, equal, Type::intType(), makeIntConst(loop->loc, 1)));
    for (std::size_t i = 0; i < scalars.size(); ++i) {
        const auto& [name, type] = scalars[i];
        const std::string& snapshot = snapshots[i].second;
        MirExprPtr same = makeBinaryExpr(
            loop->loc, "==", makeScalarLoad(loop->loc, name, type),
            makeScalarLoad(loop->loc, snapshot, type));
        replacement->statements.push_back(makeScalarStore(
            loop->loc, equal, Type::intType(),
            makeBinaryExpr(loop->loc, "*", makeScalarLoad(loop->loc, equal, Type::intType()),
                           std::move(same))));
    }
    for (std::size_t i = 0; i < arrays.size(); ++i) {
        const auto& [name, type] = arrays[i];
        const std::string& snapshot = snapshots[scalars.size() + i].second;
        replacement->statements.push_back(
            makeArrayCompare(loop->loc, name, snapshot, type, equal, names));
    }
    MirStmtPtr fallback = cloneMirStmt(*loop);
    fallback->metadata["fixed_point_versioned"] = "true";
    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = loop->loc;
    guard->condition = makeBinaryExpr(
        loop->loc, "==", makeScalarLoad(loop->loc, equal, Type::intType()),
        makeIntConst(loop->loc, 0));
    guard->thenStmt = std::move(fallback);
    replacement->statements.push_back(std::move(guard));
    loop = std::move(replacement);
    return true;
}

}  // namespace

class FixedPointLoopCollapsePass final : public MirPass {
public:
    std::string name() const override { return "fixed-point-loop-collapse"; }

    bool run(MirModule& module) override {
        bool changed = false;
        EffectAnalyzer effects(module);
        std::set<std::string> globalNames;
        for (const MirDecl& global : module.globals) globalNames.insert(global.name);
        for (MirFunction& function : module.functions) {
            if (!function.body || function.body->kind != MirStmtKind::Block) continue;
            std::unordered_map<std::string, Type> types;
            for (const MirDecl& global : module.globals) types[global.name] = global.type;
            for (const ParameterInfo& parameter : function.params) {
                types[parameter.name] = parameter.type;
            }
            collectFunctionTypes(*function.body, types);
            std::set<std::string> names = globalNames;
            collectDeclaredNames(*function.body, names);
            for (const ParameterInfo& parameter : function.params) names.insert(parameter.name);
            for (std::size_t index = 0; index < function.body->statements.size(); ++index) {
                std::set<std::string> liveAfter;
                for (std::size_t later = index + 1; later < function.body->statements.size(); ++later) {
                    std::set<std::string> writes;
                    collectStmtReadsWrites(*function.body->statements[later], liveAfter, writes);
                    if (stmtHasCall(*function.body->statements[later])) {
                        liveAfter.insert(globalNames.begin(), globalNames.end());
                    }
                }
                changed |= collapseLoop(function.body->statements[index], liveAfter,
                                        types, effects, names);
            }
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(FixedPointLoopCollapsePass)

}  // namespace mc::mir_detail

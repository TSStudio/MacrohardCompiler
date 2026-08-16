#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

constexpr std::int64_t kCacheEntryBytes = 4;
constexpr std::int64_t kModuleCacheBudgetBytes = 64LL << 20;
constexpr std::int64_t kMaximumTableEntries = 1 << 24;
constexpr std::int64_t kMinimumTableEntries = 1 << 12;
constexpr std::int64_t kPathSnapshotBudgetBytes = 2 << 10;
constexpr std::int64_t kPathCapacity =
    kPathSnapshotBudgetBytes / (2 * kCacheEntryBytes);
constexpr std::int64_t kSummaryConstant = 1;
constexpr std::int64_t kSummaryAffine = 2;
constexpr std::int64_t kEncodedPayloadMask = 0x7fffffff;
constexpr std::int64_t kEncodedConstantBit =
    static_cast<std::int64_t>(static_cast<std::int32_t>(0x80000000u));

struct AffineSummaryProof {
    std::size_t accumulator = 0;
    std::size_t state = 0;
    std::vector<std::size_t> invariantParameters;
    std::vector<std::string> globalKeys;
};

struct SummaryStorage {
    Type tableType;
    std::string values;
    std::int64_t tableSize = 0;
};

std::int64_t floorPowerOfTwo(std::int64_t value) {
    if (value <= 0) return 0;
    std::int64_t result = 1;
    while (result <= value / 2) result *= 2;
    return result;
}

std::int64_t tableEntriesForCandidates(std::size_t candidates) {
    if (candidates == 0) return 0;
    const std::int64_t share =
        kModuleCacheBudgetBytes /
        static_cast<std::int64_t>(candidates) / kCacheEntryBytes;
    if (share < kMinimumTableEntries) return 0;
    return std::min(kMaximumTableEntries, floorPowerOfTwo(share));
}

MirStmtPtr block(SourceLocation loc) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Block;
    result->loc = loc;
    return result;
}

MirStmtPtr local(SourceLocation loc, const std::string& name, const Type& type,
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

MirStmtPtr returned(SourceLocation loc, MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Return;
    result->loc = loc;
    result->expr = std::move(value);
    return result;
}

MirStmtPtr continued(SourceLocation loc) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Continue;
    result->loc = loc;
    return result;
}

MirStmtPtr conditional(SourceLocation loc, MirExprPtr condition,
                       MirStmtPtr thenStmt, MirStmtPtr elseStmt = nullptr) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::If;
    result->loc = loc;
    result->condition = std::move(condition);
    result->thenStmt = std::move(thenStmt);
    result->elseStmt = std::move(elseStmt);
    return result;
}

MirExprPtr selectExpr(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr trueValue, MirExprPtr falseValue) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = loc;
    result->type = Type::intType();
    result->operands.push_back(std::move(condition));
    result->operands.push_back(std::move(trueValue));
    result->operands.push_back(std::move(falseValue));
    return result;
}

std::unique_ptr<MirAddress> arrayAddress(SourceLocation loc,
                                         const std::string& name,
                                         const Type& type,
                                         MirExprPtr index) {
    auto result = std::make_unique<MirAddress>();
    result->loc = loc;
    result->name = name;
    result->type = type;
    result->indices.push_back(std::move(index));
    return result;
}

MirExprPtr arrayLoad(SourceLocation loc, const std::string& name,
                     const Type& type, MirExprPtr index) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Load;
    result->loc = loc;
    result->type = Type::intType();
    result->address = arrayAddress(loc, name, type, std::move(index));
    return result;
}

MirStmtPtr arrayStore(SourceLocation loc, const std::string& name,
                      const Type& type, MirExprPtr index, MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Store;
    result->loc = loc;
    result->address = arrayAddress(loc, name, type, std::move(index));
    result->expr = std::move(value);
    return result;
}

bool isAccumulatorAffine(const MirExpr& expr,
                         const std::string& accumulator) {
    const std::string* loaded = scalarLoadName(&expr);
    if (loaded && *loaded == accumulator) {
        return true;
    }
    if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) {
        return false;
    }
    if (expr.op == "+") {
        if (isAccumulatorAffine(*expr.operands[0], accumulator) &&
            !exprHasSideEffects(*expr.operands[1]) &&
            !exprReadsName(expr.operands[1].get(), accumulator)) {
            return true;
        }
        if (!exprHasSideEffects(*expr.operands[0]) &&
            !exprReadsName(expr.operands[0].get(), accumulator) &&
            isAccumulatorAffine(*expr.operands[1], accumulator)) {
            return true;
        }
    }
    if (expr.op == "-" &&
        isAccumulatorAffine(*expr.operands[0], accumulator) &&
        !exprHasSideEffects(*expr.operands[1]) &&
        !exprReadsName(expr.operands[1].get(), accumulator)) {
        return true;
    }
    return false;
}

bool proveStmt(const MirStmt& stmt, const MirFunction& function,
               std::size_t accumulator, std::size_t& recursive,
               std::size_t& terminal) {
    const std::string& accumulatorName = function.params[accumulator].name;
    if (stmt.kind == MirStmtKind::Nop) return true;
    if (stmt.kind == MirStmtKind::Local) {
        return stmt.local.type.isScalar() && stmt.local.init &&
               stmt.local.init->kind == MirInitKind::Expr &&
               stmt.local.init->expr &&
               !exprHasSideEffects(*stmt.local.init->expr) &&
               !exprReadsName(stmt.local.init->expr.get(), accumulatorName);
    }
    if (stmt.kind == MirStmtKind::Store) {
        return stmt.address && stmt.address->indices.empty() &&
               stmt.address->name != accumulatorName && stmt.expr &&
               !exprHasSideEffects(*stmt.expr) &&
               !exprReadsName(stmt.expr.get(), accumulatorName);
    }
    if (stmt.kind == MirStmtKind::Eval) {
        return stmt.expr && !exprHasSideEffects(*stmt.expr) &&
               !exprReadsName(stmt.expr.get(), accumulatorName);
    }
    if (stmt.kind == MirStmtKind::Block) {
        return std::all_of(stmt.statements.begin(), stmt.statements.end(),
                           [&](const MirStmtPtr& child) {
                               return child && proveStmt(*child, function, accumulator,
                                                         recursive, terminal);
                           });
    }
    if (stmt.kind == MirStmtKind::If) {
        if (!stmt.condition || exprHasSideEffects(*stmt.condition) ||
            exprReadsName(stmt.condition.get(), accumulatorName) ||
            !stmt.thenStmt ||
            !proveStmt(*stmt.thenStmt, function, accumulator, recursive,
                       terminal)) {
            return false;
        }
        return !stmt.elseStmt ||
               proveStmt(*stmt.elseStmt, function, accumulator, recursive,
                         terminal);
    }
    if (stmt.kind != MirStmtKind::Return || !stmt.expr) return false;
    if (stmt.expr->kind == MirExprKind::Call) {
        const MirExpr& recursiveCall = *stmt.expr;
        if (recursiveCall.callee != function.name ||
            recursiveCall.operands.size() != function.params.size()) {
            return false;
        }
        if (!isAccumulatorAffine(*recursiveCall.operands[accumulator],
                                 accumulatorName)) {
            return false;
        }
        for (std::size_t index = 0; index < recursiveCall.operands.size(); ++index) {
            if (index != accumulator &&
                (exprHasSideEffects(*recursiveCall.operands[index]) ||
                 exprReadsName(recursiveCall.operands[index].get(),
                               accumulatorName))) {
                return false;
            }
        }
        ++recursive;
        return true;
    }
    if (exprHasSideEffects(*stmt.expr)) return false;
    if (!isAccumulatorAffine(*stmt.expr, accumulatorName) &&
        exprReadsName(stmt.expr.get(), accumulatorName)) {
        return false;
    }
    ++terminal;
    return true;
}

bool isUnchangedParameter(const MirExpr& expr,
                          const ParameterInfo& parameter) {
    const std::string* loaded = scalarLoadName(&expr);
    return loaded && *loaded == parameter.name;
}

void collectTargetCalls(const MirExpr* expr, const std::string& callee,
                        std::vector<const MirExpr*>& calls) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Call && expr->callee == callee) {
        calls.push_back(expr);
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            collectTargetCalls(index.get(), callee, calls);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        collectTargetCalls(operand.get(), callee, calls);
    }
}

void collectTargetCalls(const MirInit* init, const std::string& callee,
                        std::vector<const MirExpr*>& calls) {
    if (!init) return;
    collectTargetCalls(init->expr.get(), callee, calls);
    for (const MirInitPtr& child : init->children) {
        collectTargetCalls(child.get(), callee, calls);
    }
}

void collectTargetCalls(const MirStmt& stmt, const std::string& callee,
                        std::vector<const MirExpr*>& calls) {
    collectTargetCalls(stmt.local.init.get(), callee, calls);
    collectTargetCalls(stmt.expr.get(), callee, calls);
    collectTargetCalls(stmt.secondaryExpr.get(), callee, calls);
    collectTargetCalls(stmt.condition.get(), callee, calls);
    for (const MirExprPtr& operand : stmt.operands) {
        collectTargetCalls(operand.get(), callee, calls);
    }
    if (stmt.thenStmt) collectTargetCalls(*stmt.thenStmt, callee, calls);
    if (stmt.elseStmt) collectTargetCalls(*stmt.elseStmt, callee, calls);
    if (stmt.body) collectTargetCalls(*stmt.body, callee, calls);
    for (const MirStmtPtr& child : stmt.statements) {
        collectTargetCalls(*child, callee, calls);
    }
}

bool externalInvariantParametersAreConstant(
    const MirModule& module, const MirFunction& target,
    const std::vector<std::size_t>& invariantParameters) {
    if (invariantParameters.empty()) return true;
    std::vector<std::string> values(invariantParameters.size());
    bool sawExternalCall = false;
    for (const MirFunction& function : module.functions) {
        if (!function.body || function.name == target.name) continue;
        std::vector<const MirExpr*> calls;
        collectTargetCalls(*function.body, target.name, calls);
        for (const MirExpr* call : calls) {
            if (call->operands.size() != target.params.size()) return false;
            sawExternalCall = true;
            for (std::size_t index = 0; index < invariantParameters.size(); ++index) {
                const MirExpr& argument =
                    *call->operands[invariantParameters[index]];
                if (!isScalarConst(argument)) return false;
                const std::string value = argument.value;
                if (values[index].empty()) {
                    values[index] = value;
                } else if (values[index] != value) {
                    return false;
                }
            }
        }
    }
    return sawExternalCall;
}

void countCalls(const MirExpr* expr, const std::string& callee,
                std::size_t& count) {
    if (!expr) return;
    if (expr->kind == MirExprKind::Call && expr->callee == callee) ++count;
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            countCalls(index.get(), callee, count);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        countCalls(operand.get(), callee, count);
    }
}

void countCalls(const MirInit* init, const std::string& callee,
                std::size_t& count) {
    if (!init) return;
    countCalls(init->expr.get(), callee, count);
    for (const MirInitPtr& child : init->children) {
        countCalls(child.get(), callee, count);
    }
}

void countCalls(const MirStmt& stmt, const std::string& callee,
                std::size_t& count) {
    countCalls(stmt.local.init.get(), callee, count);
    countCalls(stmt.expr.get(), callee, count);
    countCalls(stmt.secondaryExpr.get(), callee, count);
    countCalls(stmt.condition.get(), callee, count);
    for (const MirExprPtr& operand : stmt.operands) {
        countCalls(operand.get(), callee, count);
    }
    if (stmt.thenStmt) countCalls(*stmt.thenStmt, callee, count);
    if (stmt.elseStmt) countCalls(*stmt.elseStmt, callee, count);
    if (stmt.body) countCalls(*stmt.body, callee, count);
    for (const MirStmtPtr& child : stmt.statements) {
        countCalls(*child, callee, count);
    }
}

void countDeclarations(const MirStmt& statement,
                       std::unordered_map<std::string, std::size_t>& counts) {
    if (statement.kind == MirStmtKind::Local) {
        ++counts[statement.local.name];
    }
    if (statement.thenStmt) countDeclarations(*statement.thenStmt, counts);
    if (statement.elseStmt) countDeclarations(*statement.elseStmt, counts);
    if (statement.body) countDeclarations(*statement.body, counts);
    for (const MirStmtPtr& child : statement.statements) {
        countDeclarations(*child, counts);
    }
}

bool hasAmbiguousNames(const MirModule& module, const MirFunction& function) {
    std::set<std::string> globals;
    for (const MirDecl& global : module.globals) globals.insert(global.name);
    std::set<std::string> parameters;
    for (const ParameterInfo& parameter : function.params) {
        if (!parameters.insert(parameter.name).second ||
            globals.count(parameter.name) != 0) {
            return true;
        }
    }
    std::unordered_map<std::string, std::size_t> declarations;
    countDeclarations(*function.body, declarations);
    return std::any_of(
        declarations.begin(), declarations.end(),
        [&](const auto& item) {
            return item.second != 1 || parameters.count(item.first) != 0 ||
                   globals.count(item.first) != 0;
        });
}

bool moduleShadowsAny(const MirModule& module,
                      const std::vector<std::string>& names) {
    const std::set<std::string> candidates(names.begin(), names.end());
    for (const MirFunction& function : module.functions) {
        if (std::any_of(function.params.begin(), function.params.end(),
                        [&](const ParameterInfo& parameter) {
                            return candidates.count(parameter.name) != 0;
                        })) {
            return true;
        }
        if (!function.body) continue;
        std::set<std::string> declared;
        collectDeclaredNames(*function.body, declared);
        if (std::any_of(declared.begin(), declared.end(),
                        [&](const std::string& name) {
                            return candidates.count(name) != 0;
                        })) {
            return true;
        }
    }
    return false;
}

void countStores(const MirStmt& stmt, const std::string& name,
                 std::size_t& count) {
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        stmt.address->name == name) {
        ++count;
    }
    if (stmt.thenStmt) countStores(*stmt.thenStmt, name, count);
    if (stmt.elseStmt) countStores(*stmt.elseStmt, name, count);
    if (stmt.body) countStores(*stmt.body, name, count);
    for (const MirStmtPtr& child : stmt.statements) {
        countStores(*child, name, count);
    }
}

bool writeOnceBeforeCalls(const MirModule& module,
                          const MirFunction& target,
                          const std::vector<std::string>& keys) {
    if (keys.empty()) return true;
    const MirFunction* owner = nullptr;
    for (const MirFunction& function : module.functions) {
        if (!function.body || function.name == target.name) continue;
        std::size_t calls = 0;
        countCalls(*function.body, target.name, calls);
        if (calls == 0) continue;
        if (owner) return false;
        owner = &function;
    }
    if (!owner || !owner->body ||
        owner->body->kind != MirStmtKind::Block) {
        return false;
    }
    for (const std::string& key : keys) {
        std::size_t totalStores = 0;
        for (const MirFunction& function : module.functions) {
            if (function.body) countStores(*function.body, key, totalStores);
        }
        if (totalStores != 1) return false;
        bool sawStore = false;
        for (const MirStmtPtr& statement : owner->body->statements) {
            std::size_t stores = 0;
            std::size_t calls = 0;
            countStores(*statement, key, stores);
            countCalls(*statement, target.name, calls);
            if (calls != 0 && !sawStore) return false;
            if (stores != 0) {
                if (stores != 1 || statement->kind != MirStmtKind::Store ||
                    !statement->address || !statement->address->indices.empty() ||
                    statement->address->name != key) {
                    return false;
                }
                sawStore = true;
            }
        }
        if (!sawStore) return false;
    }
    return true;
}

bool proveFunction(const MirModule& module, const MirFunction& function,
                   AffineSummaryProof& proof) {
    if (!function.body || function.metadata.count("affine_state_cache") != 0 ||
        function.returnType.scalar != ScalarKind::Int ||
        !function.returnType.isScalar() || function.params.size() < 2 ||
        std::any_of(function.params.begin(), function.params.end(),
                    [](const ParameterInfo& parameter) {
                        return parameter.type.scalar != ScalarKind::Int ||
                               !parameter.type.isScalar();
                    })) {
        return false;
    }
    if (hasAmbiguousNames(module, function)) return false;
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(*function.body, reads, writes);
    for (const MirDecl& global : module.globals) {
        if (writes.count(global.name) != 0) return false;
        if (reads.count(global.name) == 0) continue;
        if (global.type.scalar != ScalarKind::Int || !global.type.isScalar()) {
            return false;
        }
        if (!global.isConst) {
            proof.globalKeys.push_back(global.name);
        }
    }
    std::vector<const MirExpr*> recursiveCalls;
    collectTargetCalls(*function.body, function.name, recursiveCalls);
    for (std::size_t accumulator = 0; accumulator < function.params.size();
         ++accumulator) {
        std::size_t recursive = 0;
        std::size_t terminal = 0;
        if (!proveStmt(*function.body, function, accumulator, recursive,
                       terminal) ||
            recursive == 0 || terminal == 0) {
            continue;
        }
        std::vector<std::size_t> changingParameters;
        std::vector<std::size_t> invariantParameters;
        for (std::size_t parameter = 0; parameter < function.params.size();
             ++parameter) {
            if (parameter == accumulator) continue;
            bool unchanged = std::all_of(
                recursiveCalls.begin(), recursiveCalls.end(),
                [&](const MirExpr* call) {
                    return call->operands.size() == function.params.size() &&
                           isUnchangedParameter(*call->operands[parameter],
                                                function.params[parameter]);
                });
            (unchanged ? invariantParameters : changingParameters)
                .push_back(parameter);
        }
        if (changingParameters.size() != 1 ||
            !externalInvariantParametersAreConstant(
                module, function, invariantParameters)) {
            continue;
        }
        proof.accumulator = accumulator;
        proof.state = changingParameters.front();
        proof.invariantParameters = std::move(invariantParameters);
        return !moduleShadowsAny(module, proof.globalKeys) &&
               writeOnceBeforeCalls(module, function, proof.globalKeys);
    }
    return false;
}

std::string prefixFor(const MirModule& module,
                      const MirFunction& function) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& item : module.functions) {
        names.insert(item.name);
        for (const ParameterInfo& parameter : item.params) {
            names.insert(parameter.name);
        }
        if (item.body) collectDeclaredNames(*item.body, names);
    }
    std::string base = "__mc_affine_state_cache_" + function.name;
    std::string result = base;
    auto clashes = [&](const std::string& prefix) {
        return std::any_of(names.begin(), names.end(),
                           [&](const std::string& name) {
                               return name == prefix ||
                                      name.rfind(prefix + "_", 0) == 0;
                           });
    };
    for (std::size_t suffix = 1; clashes(result); ++suffix) {
        result = base + "_" + std::to_string(suffix);
    }
    return result;
}

void addGlobal(MirModule& module, SourceLocation loc,
               const std::string& name, const Type& type) {
    MirDecl global;
    global.loc = loc;
    global.name = name;
    global.type = type;
    global.metadata["affine_state_cache"] = "cache";
    module.globals.push_back(std::move(global));
}

MirExprPtr inRange(SourceLocation loc, const std::string& state,
                   std::int64_t tableSize) {
    return makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(loc, ">=", makeScalarLoad(loc, state, Type::intType()),
                       makeIntConst(loc, 0)),
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, state, Type::intType()),
                       makeIntConst(loc, tableSize)));
}

MirExprPtr cachedValueLoad(SourceLocation loc, const SummaryStorage& storage,
                           const std::string& state) {
    return arrayLoad(loc, storage.values, storage.tableType,
                     makeScalarLoad(loc, state, Type::intType()));
}

struct RewriteNames {
    std::string done;
    std::string result;
    std::string resultKind;
    std::string resultValue;
    std::string nextState;
    std::string nextAccumulator;
};

MirStmtPtr rewriteDecision(const MirStmt& stmt, const MirFunction& function,
                           const AffineSummaryProof& proof,
                           const RewriteNames& names) {
    if (stmt.kind == MirStmtKind::Nop) return cloneMirStmt(stmt);
    if (stmt.kind == MirStmtKind::Block) {
        MirStmtPtr result = block(stmt.loc);
        for (const MirStmtPtr& child : stmt.statements) {
            result->statements.push_back(
                rewriteDecision(*child, function, proof, names));
        }
        return result;
    }
    if (stmt.kind == MirStmtKind::If) {
        return conditional(
            stmt.loc, cloneMirExpr(*stmt.condition),
            rewriteDecision(*stmt.thenStmt, function, proof, names),
            stmt.elseStmt
                ? rewriteDecision(*stmt.elseStmt, function, proof, names)
                : nullptr);
    }
    if (stmt.kind != MirStmtKind::Return || !stmt.expr) {
        return cloneMirStmt(stmt);
    }

    MirStmtPtr result = block(stmt.loc);
    const std::string& accumulator =
        function.params[proof.accumulator].name;
    const std::string& state = function.params[proof.state].name;
    if (stmt.expr->kind == MirExprKind::Call) {
        const MirExpr& recursive = *stmt.expr;
        result->statements.push_back(makeScalarStore(
            stmt.loc, names.nextState, Type::intType(),
            cloneMirExpr(*recursive.operands[proof.state])));
        result->statements.push_back(makeScalarStore(
            stmt.loc, names.nextAccumulator, Type::intType(),
            cloneMirExpr(*recursive.operands[proof.accumulator])));
        result->statements.push_back(makeScalarStore(
            stmt.loc, state, Type::intType(),
            makeScalarLoad(stmt.loc, names.nextState, Type::intType())));
        result->statements.push_back(makeScalarStore(
            stmt.loc, accumulator, Type::intType(),
            makeScalarLoad(stmt.loc, names.nextAccumulator, Type::intType())));
        result->statements.push_back(continued(stmt.loc));
        return result;
    }

    const bool affine = isAccumulatorAffine(*stmt.expr, accumulator);
    result->statements.push_back(makeScalarStore(
        stmt.loc, names.result, Type::intType(), cloneMirExpr(*stmt.expr)));
    result->statements.push_back(makeScalarStore(
        stmt.loc, names.resultKind, Type::intType(),
        makeIntConst(stmt.loc, affine ? kSummaryAffine : kSummaryConstant)));
    result->statements.push_back(makeScalarStore(
        stmt.loc, names.resultValue, Type::intType(),
        affine ? makeBinaryExpr(
                     stmt.loc, "-",
                     makeScalarLoad(stmt.loc, names.result, Type::intType()),
                     makeScalarLoad(stmt.loc, accumulator, Type::intType()))
               : makeScalarLoad(stmt.loc, names.result, Type::intType())));
    result->statements.push_back(makeScalarStore(
        stmt.loc, names.done, Type::intType(), makeIntConst(stmt.loc, 1)));
    result->statements.push_back(continued(stmt.loc));
    return result;
}

bool applySummary(MirModule& module, MirFunction& function,
                  const AffineSummaryProof& proof, std::int64_t tableSize) {
    const SourceLocation loc = function.loc;
    const std::string prefix = prefixFor(module, function);
    SummaryStorage storage;
    storage.tableType = Type::intType();
    storage.tableType.dims.push_back(tableSize);
    storage.values = prefix + "_values";
    storage.tableSize = tableSize;
    addGlobal(module, loc, storage.values, storage.tableType);

    Type pathType = Type::intType();
    pathType.dims.push_back(kPathCapacity);
    const std::string pathStates = prefix + "_path_states";
    const std::string pathAccumulators = prefix + "_path_accumulators";
    const std::string pathCount = prefix + "_path_count";
    const std::string encoded = prefix + "_encoded";
    const std::string publishValue = prefix + "_publish_value";
    const std::string publishState = prefix + "_publish_state";
    const std::string publishAccumulator =
        prefix + "_publish_accumulator";
    RewriteNames names{
        prefix + "_done", prefix + "_result", prefix + "_result_kind",
        prefix + "_result_value", prefix + "_next_state",
        prefix + "_next_accumulator"};

    MirStmtPtr body = block(loc);
    body->statements.push_back(local(loc, pathStates, pathType));
    body->statements.push_back(local(loc, pathAccumulators, pathType));
    body->statements.push_back(
        local(loc, pathCount, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(
        local(loc, names.done, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(
        local(loc, names.result, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(
        local(loc, names.resultKind, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(
        local(loc, names.resultValue, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(
        local(loc, names.nextState, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(local(
        loc, names.nextAccumulator, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(
        local(loc, encoded, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(
        local(loc, publishValue, Type::intType(), makeIntConst(loc, 0)));

    const std::string& state = function.params[proof.state].name;
    const std::string& accumulator =
        function.params[proof.accumulator].name;
    auto resolve = std::make_unique<MirStmt>();
    resolve->kind = MirStmtKind::While;
    resolve->loc = loc;
    resolve->condition = makeBinaryExpr(
        loc, "==", makeScalarLoad(loc, names.done, Type::intType()),
        makeIntConst(loc, 0));
    resolve->body = block(loc);

    auto record = block(loc);
    record->statements.push_back(arrayStore(
        loc, pathStates, pathType,
        makeScalarLoad(loc, pathCount, Type::intType()),
        makeScalarLoad(loc, state, Type::intType())));
    record->statements.push_back(arrayStore(
        loc, pathAccumulators, pathType,
        makeScalarLoad(loc, pathCount, Type::intType()),
        makeScalarLoad(loc, accumulator, Type::intType())));
    record->statements.push_back(makeScalarStore(
        loc, pathCount, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, pathCount, Type::intType()),
                       makeIntConst(loc, 1))));
    resolve->body->statements.push_back(conditional(
        loc,
        makeBinaryExpr(
            loc, "&&", inRange(loc, state, storage.tableSize),
            makeBinaryExpr(loc, "<",
                           makeScalarLoad(loc, pathCount, Type::intType()),
                           makeIntConst(loc, kPathCapacity))),
        std::move(record)));

    auto lookup = block(loc);
    lookup->statements.push_back(makeScalarStore(
        loc, encoded, Type::intType(), cachedValueLoad(loc, storage, state)));
    auto hit = block(loc);
    hit->statements.push_back(makeScalarStore(
        loc, names.resultKind, Type::intType(),
        selectExpr(
            loc,
            makeBinaryExpr(loc, "<",
                           makeScalarLoad(loc, encoded, Type::intType()),
                           makeIntConst(loc, 0)),
            makeIntConst(loc, kSummaryConstant),
            makeIntConst(loc, kSummaryAffine))));
    hit->statements.push_back(makeScalarStore(
        loc, names.resultValue, Type::intType(),
        selectExpr(
            loc,
            makeBinaryExpr(loc, "<",
                           makeScalarLoad(loc, encoded, Type::intType()),
                           makeIntConst(loc, 0)),
            makeBinaryExpr(loc, "&",
                           makeScalarLoad(loc, encoded, Type::intType()),
                           makeIntConst(loc, kEncodedPayloadMask)),
            makeBinaryExpr(loc, "-",
                           makeScalarLoad(loc, encoded, Type::intType()),
                           makeIntConst(loc, 1)))));
    hit->statements.push_back(makeScalarStore(
        loc, names.result, Type::intType(),
        selectExpr(
            loc,
            makeBinaryExpr(loc, ">", makeScalarLoad(loc, encoded, Type::intType()),
                           makeIntConst(loc, 0)),
            makeBinaryExpr(
                loc, "+",
                makeScalarLoad(loc, accumulator, Type::intType()),
                makeScalarLoad(loc, names.resultValue, Type::intType())),
            makeScalarLoad(loc, names.resultValue, Type::intType()))));
    hit->statements.push_back(makeScalarStore(
        loc, names.done, Type::intType(), makeIntConst(loc, 1)));
    hit->statements.push_back(continued(loc));
    lookup->statements.push_back(conditional(
        loc,
        makeBinaryExpr(loc, "!=", makeScalarLoad(loc, encoded, Type::intType()),
                       makeIntConst(loc, 0)),
        std::move(hit)));

    resolve->body->statements.push_back(conditional(
        loc, inRange(loc, state, storage.tableSize), std::move(lookup)));
    resolve->body->statements.push_back(
        rewriteDecision(*function.body, function, proof, names));
    resolve->metadata["affine_state_cache"] = "iterative-resolver";
    body->statements.push_back(std::move(resolve));

    body->statements.push_back(
        local(loc, publishState, Type::intType(), makeIntConst(loc, 0)));
    body->statements.push_back(local(
        loc, publishAccumulator, Type::intType(), makeIntConst(loc, 0)));
    auto publish = std::make_unique<MirStmt>();
    publish->kind = MirStmtKind::While;
    publish->loc = loc;
    publish->condition = makeBinaryExpr(
        loc, ">", makeScalarLoad(loc, pathCount, Type::intType()),
        makeIntConst(loc, 0));
    publish->body = block(loc);
    publish->body->statements.push_back(makeScalarStore(
        loc, pathCount, Type::intType(),
        makeBinaryExpr(loc, "-",
                       makeScalarLoad(loc, pathCount, Type::intType()),
                       makeIntConst(loc, 1))));
    publish->body->statements.push_back(makeScalarStore(
        loc, publishState, Type::intType(),
        arrayLoad(loc, pathStates, pathType,
                  makeScalarLoad(loc, pathCount, Type::intType()))));
    publish->body->statements.push_back(makeScalarStore(
        loc, publishAccumulator, Type::intType(),
        arrayLoad(loc, pathAccumulators, pathType,
                  makeScalarLoad(loc, pathCount, Type::intType()))));
    publish->body->statements.push_back(makeScalarStore(
        loc, publishValue, Type::intType(),
        selectExpr(
            loc,
            makeBinaryExpr(
                loc, "==",
                makeScalarLoad(loc, names.resultKind, Type::intType()),
                makeIntConst(loc, kSummaryAffine)),
            makeBinaryExpr(
                loc, "-",
                makeScalarLoad(loc, names.result, Type::intType()),
                makeScalarLoad(loc, publishAccumulator, Type::intType())),
            makeScalarLoad(loc, names.result, Type::intType()))));
    MirExprPtr encodedValue = selectExpr(
        loc,
        makeBinaryExpr(
            loc, "==",
            makeScalarLoad(loc, names.resultKind, Type::intType()),
            makeIntConst(loc, kSummaryAffine)),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, publishValue, Type::intType()),
                       makeIntConst(loc, 1)),
        makeBinaryExpr(loc, "|",
                       makeScalarLoad(loc, publishValue, Type::intType()),
                       makeIntConst(loc, kEncodedConstantBit)));
    // A slot is the complete summary: it has no separately published payload.
    // Stable invariant inputs make its encoding a deterministic function of the
    // state, so racing path-compression writers store the same aligned i32 word.
    MirStmtPtr publishEncoded = arrayStore(
        loc, storage.values, storage.tableType,
        makeScalarLoad(loc, publishState, Type::intType()),
        std::move(encodedValue));
    publish->body->statements.push_back(conditional(
        loc,
        makeBinaryExpr(
            loc, "&&",
            makeBinaryExpr(loc, ">=",
                           makeScalarLoad(loc, publishValue, Type::intType()),
                           makeIntConst(loc, 0)),
            makeBinaryExpr(
                loc, "||",
                makeBinaryExpr(
                    loc, "==",
                    makeScalarLoad(loc, names.resultKind, Type::intType()),
                    makeIntConst(loc, kSummaryConstant)),
                makeBinaryExpr(
                    loc, "<",
                    makeScalarLoad(loc, publishValue, Type::intType()),
                    makeIntConst(loc, kEncodedPayloadMask)))),
        std::move(publishEncoded)));
    publish->metadata["affine_state_cache"] = "path-compression-publish";
    body->statements.push_back(std::move(publish));
    body->statements.push_back(
        returned(loc, makeScalarLoad(loc, names.result, Type::intType())));
    body->metadata["affine_state_cache"] =
        "iterative-path-compression-v1";
    function.body = std::move(body);
    function.metadata["affine_state_cache"] =
        "iterative-path-compression-v1";
    function.metadata["affine_state_cache_state"] = state;
    function.metadata["affine_state_cache_accumulator"] = accumulator;
    function.metadata["affine_state_cache_storage"] = storage.values;
    function.metadata["affine_state_cache_table_size"] =
        std::to_string(storage.tableSize);
    function.metadata["affine_state_cache_path_capacity"] =
        std::to_string(kPathCapacity);
    function.metadata["affine_state_cache_publication"] =
        "single-word-idempotent-encoded";
    function.metadata["affine_state_cache_configuration"] =
        "invariants-write-once-before-calls";
    function.metadata["affine_state_cache_module_budget_bytes"] =
        std::to_string(kModuleCacheBudgetBytes);
    function.metadata["parallel_call_effect"] =
        "stable-read-idempotent-cache";
    return true;
}

class AffineStateCachePass final : public MirPass {
public:
    std::string name() const override {
        return "affine-state-cache";
    }

    bool run(MirModule& module) override {
        std::vector<std::pair<std::size_t, AffineSummaryProof>> candidates;
        for (std::size_t index = 0; index < module.functions.size(); ++index) {
            AffineSummaryProof proof;
            if (proveFunction(module, module.functions[index], proof)) {
                candidates.emplace_back(index, std::move(proof));
            }
        }
        bool changed = false;
        const std::int64_t tableSize =
            tableEntriesForCandidates(candidates.size());
        if (tableSize == 0) return false;
        for (auto& candidate : candidates) {
            changed |= applySummary(module, module.functions[candidate.first],
                                    candidate.second, tableSize);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(AffineStateCachePass)

}  // namespace mc::mir_detail

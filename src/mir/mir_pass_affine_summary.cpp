#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

constexpr std::int64_t kTableSize = 1 << 24;
constexpr std::int64_t kPathCapacity = 256;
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
};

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

MirExprPtr arrayPointer(SourceLocation loc, const std::string& name,
                        const Type& type, MirExprPtr index) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Address;
    result->loc = loc;
    result->type = type.elementAfter(1);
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

MirExprPtr call(SourceLocation loc, const std::string& callee,
                std::vector<MirExprPtr> operands) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Call;
    result->loc = loc;
    result->type = Type::intType();
    result->callee = callee;
    result->operands = std::move(operands);
    return result;
}

MirStmtPtr eval(SourceLocation loc, MirExprPtr expression) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Eval;
    result->loc = loc;
    result->expr = std::move(expression);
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
        return stmt.local.type.isScalar() &&
               (!stmt.local.init ||
                (stmt.local.init->kind == MirInitKind::Expr &&
                 stmt.local.init->expr &&
                 !exprHasSideEffects(*stmt.local.init->expr) &&
                 !exprReadsName(stmt.local.init->expr.get(), accumulatorName)));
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

void collectTargetCalls(const MirStmt& stmt, const std::string& callee,
                        std::vector<const MirExpr*>& calls) {
    if (stmt.local.init && stmt.local.init->expr) {
        collectTargetCalls(stmt.local.init->expr.get(), callee, calls);
    }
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

void countCalls(const MirStmt& stmt, const std::string& callee,
                std::size_t& count) {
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
        return writeOnceBeforeCalls(module, function, proof.globalKeys);
    }
    return false;
}

std::string prefixFor(const MirModule& module,
                      const MirFunction& function) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& item : module.functions) names.insert(item.name);
    std::string base = "__mc_affine_state_cache_" + function.name;
    std::string result = base;
    for (std::size_t suffix = 1; names.count(result) != 0; ++suffix) {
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

MirExprPtr inRange(SourceLocation loc, const std::string& state) {
    return makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(loc, ">=", makeScalarLoad(loc, state, Type::intType()),
                       makeIntConst(loc, 0)),
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, state, Type::intType()),
                       makeIntConst(loc, kTableSize)));
}

MirExprPtr atomicValueLoad(SourceLocation loc, const SummaryStorage& storage,
                           const std::string& state) {
    std::vector<MirExprPtr> operands;
    operands.push_back(arrayPointer(
        loc, storage.values, storage.tableType,
        makeScalarLoad(loc, state, Type::intType())));
    return call(loc, "__macrohard_atomic_load_i32", std::move(operands));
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

void addAtomicExternals(MirModule& module) {
    auto add = [&](const std::string& name, std::vector<ParameterInfo> params) {
        if (std::any_of(module.externals.begin(), module.externals.end(),
                        [&](const FunctionInfo& function) {
                            return function.name == name;
                        })) {
            return;
        }
        FunctionInfo function;
        function.name = name;
        function.returnType = Type::intType();
        function.params = std::move(params);
        function.builtin = true;
        module.externals.push_back(std::move(function));
    };
    Type pointer = Type::intType();
    pointer.dims.push_back(-1);
    add("__macrohard_atomic_load_i32", {{"address", pointer}});
    add("__macrohard_atomic_store_release_i32",
        {{"address", pointer}, {"value", Type::intType()}});
}

bool applySummary(MirModule& module, MirFunction& function,
                  const AffineSummaryProof& proof) {
    const SourceLocation loc = function.loc;
    const std::string prefix = prefixFor(module, function);
    SummaryStorage storage;
    storage.tableType = Type::intType();
    storage.tableType.dims.push_back(kTableSize);
    storage.values = prefix + "_values";
    addGlobal(module, loc, storage.values, storage.tableType);
    addAtomicExternals(module);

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
            loc, "&&", inRange(loc, state),
            makeBinaryExpr(loc, "<",
                           makeScalarLoad(loc, pathCount, Type::intType()),
                           makeIntConst(loc, kPathCapacity))),
        std::move(record)));

    auto lookup = block(loc);
    lookup->statements.push_back(makeScalarStore(
        loc, encoded, Type::intType(), atomicValueLoad(loc, storage, state)));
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
        loc, inRange(loc, state), std::move(lookup)));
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
    std::vector<MirExprPtr> publishOperands;
    publishOperands.push_back(arrayPointer(
        loc, storage.values, storage.tableType,
        makeScalarLoad(loc, publishState, Type::intType())));
    publishOperands.push_back(selectExpr(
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
                       makeIntConst(loc, kEncodedConstantBit))));
    MirStmtPtr publishEncoded = eval(
        loc, call(loc, "__macrohard_atomic_store_release_i32",
                  std::move(publishOperands)));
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
        std::to_string(kTableSize);
    function.metadata["affine_state_cache_path_capacity"] =
        std::to_string(kPathCapacity);
    function.metadata["affine_state_cache_publication"] =
        "single-word-release-encoded";
    function.metadata["affine_state_cache_configuration"] =
        "write-once-before-calls";
    function.metadata["parallel_call_effect"] =
        "stable-read-atomic-cache";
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
        for (auto& candidate : candidates) {
            changed |= applySummary(module, module.functions[candidate.first],
                                    candidate.second);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(AffineStateCachePass)

}  // namespace mc::mir_detail

#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

constexpr std::int64_t kEncodedPayloadMask = 0x7fffffff;

MirStmtPtr makeBlock(SourceLocation loc) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Block;
    result->loc = loc;
    return result;
}

MirStmtPtr makeLocal(SourceLocation loc, const std::string& name,
                     MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Local;
    result->loc = loc;
    result->local.loc = loc;
    result->local.name = name;
    result->local.type = Type::intType();
    result->local.init = std::make_unique<MirInit>();
    result->local.init->kind = MirInitKind::Expr;
    result->local.init->loc = loc;
    result->local.init->expr = std::move(value);
    return result;
}

MirStmtPtr makeReturn(SourceLocation loc, MirExprPtr value) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Return;
    result->loc = loc;
    result->expr = std::move(value);
    return result;
}

MirStmtPtr makeIf(SourceLocation loc, MirExprPtr condition,
                  MirStmtPtr thenStatement) {
    auto result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::If;
    result->loc = loc;
    result->condition = std::move(condition);
    result->thenStmt = std::move(thenStatement);
    return result;
}

MirExprPtr makeSelect(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr whenTrue, MirExprPtr whenFalse) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Select;
    result->loc = loc;
    result->type = Type::intType();
    result->operands.push_back(std::move(condition));
    result->operands.push_back(std::move(whenTrue));
    result->operands.push_back(std::move(whenFalse));
    return result;
}

MirExprPtr makeCall(SourceLocation loc, const std::string& callee,
                    std::vector<MirExprPtr> operands) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Call;
    result->loc = loc;
    result->type = Type::intType();
    result->callee = callee;
    result->operands = std::move(operands);
    return result;
}

MirExprPtr makeArrayPointer(SourceLocation loc, const MirDecl& storage,
                            const std::string& state) {
    auto address = std::make_unique<MirAddress>();
    address->loc = loc;
    address->name = storage.name;
    address->type = storage.type;
    address->indices.push_back(
        makeScalarLoad(loc, state, Type::intType()));

    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Address;
    result->loc = loc;
    result->type = storage.type.elementAfter(1);
    result->address = std::move(address);
    return result;
}

MirExprPtr makeArrayLoad(SourceLocation loc, const MirDecl& storage,
                         const std::string& state) {
    MirExprPtr result = makeArrayPointer(loc, storage, state);
    result->kind = MirExprKind::Load;
    result->type = Type::intType();
    return result;
}

bool expressionCalls(const MirExpr* expression, const std::string& callee) {
    if (!expression) return false;
    if (expression->kind == MirExprKind::Call &&
        expression->callee == callee) {
        return true;
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (expressionCalls(index.get(), callee)) return true;
        }
    }
    return std::any_of(
        expression->operands.begin(), expression->operands.end(),
        [&](const MirExprPtr& operand) {
            return expressionCalls(operand.get(), callee);
        });
}

bool initializerCalls(const MirInit* initializer, const std::string& callee) {
    if (!initializer) return false;
    if (expressionCalls(initializer->expr.get(), callee)) return true;
    return std::any_of(initializer->children.begin(),
                       initializer->children.end(),
                       [&](const MirInitPtr& child) {
                           return initializerCalls(child.get(), callee);
                       });
}

bool statementCalls(const MirStmt& statement, const std::string& callee) {
    auto addressCalls = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return false;
        return std::any_of(
            address->indices.begin(), address->indices.end(),
            [&](const MirExprPtr& index) {
                return expressionCalls(index.get(), callee);
            });
    };
    if (addressCalls(statement.address) ||
        addressCalls(statement.sourceAddress) ||
        addressCalls(statement.coefficientAddress) ||
        expressionCalls(statement.expr.get(), callee) ||
        expressionCalls(statement.secondaryExpr.get(), callee) ||
        expressionCalls(statement.condition.get(), callee)) {
        return true;
    }
    if (initializerCalls(statement.local.init.get(), callee)) {
        return true;
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (expressionCalls(operand.get(), callee)) return true;
    }
    if (statement.thenStmt && statementCalls(*statement.thenStmt, callee)) {
        return true;
    }
    if (statement.elseStmt && statementCalls(*statement.elseStmt, callee)) {
        return true;
    }
    if (statement.body && statementCalls(*statement.body, callee)) return true;
    return std::any_of(
        statement.statements.begin(), statement.statements.end(),
        [&](const MirStmtPtr& child) {
            return statementCalls(*child, callee);
        });
}

std::string freshFunctionName(const MirModule& module,
                              const std::string& stem) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& function : module.functions) {
        names.insert(function.name);
    }
    if (!names.count(stem)) return stem;
    for (std::size_t suffix = 1;; ++suffix) {
        const std::string candidate = stem + "_" + std::to_string(suffix);
        if (!names.count(candidate)) return candidate;
    }
}

std::string freshWrapperLocalName(const MirModule& module,
                                  const MirFunction& function,
                                  const std::string& stem) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const ParameterInfo& parameter : function.params) {
        names.insert(parameter.name);
    }
    std::string candidate = stem;
    for (std::size_t suffix = 1; names.count(candidate) != 0; ++suffix) {
        candidate = stem + "_" + std::to_string(suffix);
    }
    return candidate;
}

const ParameterInfo* findScalarParameter(const MirFunction& function,
                                         const std::string& name) {
    auto found = std::find_if(
        function.params.begin(), function.params.end(),
        [&](const ParameterInfo& parameter) {
            return parameter.name == name && parameter.type.isScalar() &&
                   parameter.type.scalar == ScalarKind::Int;
        });
    return found == function.params.end() ? nullptr : &*found;
}

bool splitFastPath(MirModule& module, std::size_t functionIndex) {
    MirFunction& function = module.functions[functionIndex];
    const auto version = function.metadata.find("affine_state_cache");
    const auto stateMetadata =
        function.metadata.find("affine_state_cache_state");
    const auto accumulatorMetadata =
        function.metadata.find("affine_state_cache_accumulator");
    const auto storageMetadata =
        function.metadata.find("affine_state_cache_storage");
    const auto tableSizeMetadata =
        function.metadata.find("affine_state_cache_table_size");
    if (!function.body ||
        function.metadata.count("affine_cache_fastpath") != 0 ||
        version == function.metadata.end() ||
        version->second != "iterative-path-compression-v1" ||
        stateMetadata == function.metadata.end() ||
        accumulatorMetadata == function.metadata.end() ||
        storageMetadata == function.metadata.end() ||
        tableSizeMetadata == function.metadata.end() ||
        statementCalls(*function.body, function.name)) {
        return false;
    }

    std::int64_t tableSize = 0;
    if (!parseExactInt(tableSizeMetadata->second, tableSize) ||
        tableSize <= 0 ||
        !findScalarParameter(function, stateMetadata->second) ||
        !findScalarParameter(function, accumulatorMetadata->second)) {
        return false;
    }
    auto storage = std::find_if(
        module.globals.begin(), module.globals.end(),
        [&](const MirDecl& declaration) {
            return declaration.name == storageMetadata->second &&
                   declaration.type.scalar == ScalarKind::Int &&
                   declaration.type.dims.size() == 1 &&
                   declaration.type.dims.front() == tableSize;
        });
    if (storage == module.globals.end()) return false;

    const SourceLocation loc = function.loc;
    const std::string originalName = function.name;
    const std::string resolverName =
        freshFunctionName(module, originalName + "__affine_cache_resolve");
    const std::string encoded = freshWrapperLocalName(
        module, function, "__mc_affine_cache_fast_encoded");

    MirStmtPtr wrapper = makeBlock(loc);
    wrapper->statements.push_back(
        makeLocal(loc, encoded, makeIntConst(loc, 0)));
    MirStmtPtr inRangeBody = makeBlock(loc);
    inRangeBody->statements.push_back(makeScalarStore(
        loc, encoded, Type::intType(),
        makeArrayLoad(loc, *storage, stateMetadata->second)));

    MirExprPtr constantResult = makeBinaryExpr(
        loc, "&", makeScalarLoad(loc, encoded, Type::intType()),
        makeIntConst(loc, kEncodedPayloadMask));
    MirExprPtr affineResult = makeBinaryExpr(
        loc, "+",
        makeScalarLoad(loc, accumulatorMetadata->second, Type::intType()),
        makeBinaryExpr(loc, "-",
                       makeScalarLoad(loc, encoded, Type::intType()),
                       makeIntConst(loc, 1)));
    inRangeBody->statements.push_back(makeIf(
        loc,
        makeBinaryExpr(loc, "!=",
                       makeScalarLoad(loc, encoded, Type::intType()),
                       makeIntConst(loc, 0)),
        makeReturn(
            loc,
            makeSelect(
                loc,
                makeBinaryExpr(loc, "<",
                               makeScalarLoad(loc, encoded, Type::intType()),
                               makeIntConst(loc, 0)),
                std::move(constantResult), std::move(affineResult)))));
    wrapper->statements.push_back(makeIf(
        loc,
        makeBinaryExpr(
            loc, "&&",
            makeBinaryExpr(
                loc, ">=",
                makeScalarLoad(loc, stateMetadata->second, Type::intType()),
                makeIntConst(loc, 0)),
            makeBinaryExpr(
                loc, "<",
                makeScalarLoad(loc, stateMetadata->second, Type::intType()),
                makeIntConst(loc, tableSize))),
        std::move(inRangeBody)));

    std::vector<MirExprPtr> resolverOperands;
    for (const ParameterInfo& parameter : function.params) {
        resolverOperands.push_back(
            makeScalarLoad(loc, parameter.name, parameter.type));
    }
    wrapper->statements.push_back(makeReturn(
        loc, makeCall(loc, resolverName, std::move(resolverOperands))));
    wrapper->metadata["affine_cache_fastpath"] = "guarded-wrapper";

    MirFunction resolver;
    resolver.loc = function.loc;
    resolver.name = resolverName;
    resolver.returnType = function.returnType;
    resolver.params = function.params;
    resolver.body = std::move(function.body);
    resolver.metadata = function.metadata;
    resolver.metadata.erase("parallel_call_effect");
    resolver.metadata["affine_cache_fastpath"] = "resolver";

    function.body = std::move(wrapper);
    function.metadata["affine_cache_fastpath"] = "wrapper-v1";
    function.metadata["affine_cache_fastpath_resolver"] = resolverName;
    module.functions.push_back(std::move(resolver));
    return true;
}

class AffineCacheFastpathPass final : public MirPass {
public:
    std::string name() const override { return "affine-cache-fastpath"; }

    bool run(MirModule& module) override {
        const std::size_t originalFunctionCount = module.functions.size();
        bool changed = false;
        for (std::size_t index = 0; index < originalFunctionCount; ++index) {
            changed |= splitFastPath(module, index);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(AffineCacheFastpathPass)

}  // namespace mc::mir_detail

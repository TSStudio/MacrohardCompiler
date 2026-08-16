#include "mir_pass_modular_domain.h"

#include <limits>
#include <optional>

namespace mc::mir_detail {
namespace {

struct RegionEffect {
    std::string function;
    std::size_t arrayParameter = 0;
    std::size_t offsetParameter = 0;
    std::size_t extentParameter = 0;
    modular_domain::Proof proof;
    const MirStmt* establishingLoop = nullptr;
};

struct RegionFact {
    std::string array;
    std::string offset;
    std::string extent;
    std::set<std::string> dependencies;
    std::int64_t lower = 0;
    std::int64_t upper = 0;
};

using Effects = std::unordered_map<std::string, std::vector<RegionEffect>>;

bool isAddressValue(const MirExpr& expression, std::string& name) {
    if (expression.kind != MirExprKind::Address || !expression.address ||
        !expression.address->indices.empty()) {
        return false;
    }
    name = expression.address->name;
    return true;
}

std::optional<std::int64_t> constantValue(
    const MirExpr& expression,
    const std::unordered_map<std::string, std::int64_t>& constants) {
    if (isScalarConst(expression)) return intValue(expression);
    const std::string* name = scalarLoadName(&expression);
    if (!name) return std::nullopt;
    const auto found = constants.find(*name);
    return found == constants.end()
               ? std::optional<std::int64_t>{}
               : std::optional<std::int64_t>{found->second};
}

std::optional<std::int64_t> consistentStoredModulus(
    const MirStmt& loop, const std::string& array,
    const std::unordered_map<std::string, std::int64_t>& constants) {
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block || stmtHasCall(loop)) {
        return std::nullopt;
    }
    std::int64_t modulus = 0;
    std::size_t stores = 0;
    for (const MirStmtPtr& statement : loop.body->statements) {
        if (statement->kind != MirStmtKind::Store || !statement->address ||
            statement->address->name != array ||
            statement->address->indices.empty()) {
            continue;
        }
        if (!statement->expr || statement->expr->kind != MirExprKind::Binary ||
            statement->expr->op != "%" ||
            statement->expr->operands.size() != 2) {
            return std::nullopt;
        }
        const std::optional<std::int64_t> candidate =
            constantValue(*statement->expr->operands[1], constants);
        if (!candidate || *candidate <= 0 ||
            *candidate > std::numeric_limits<std::int32_t>::max() ||
            (modulus != 0 && modulus != *candidate)) {
            return std::nullopt;
        }
        modulus = *candidate;
        ++stores;
    }
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(loop, reads, writes);
    if (writes.count(array) != 0) {
        std::size_t totalStores = 0;
        std::function<void(const MirStmt&)> countStores =
            [&](const MirStmt& statement) {
                if (statement.kind == MirStmtKind::Store && statement.address &&
                    statement.address->name == array) {
                    ++totalStores;
                }
                if (statement.thenStmt) countStores(*statement.thenStmt);
                if (statement.elseStmt) countStores(*statement.elseStmt);
                if (statement.body) countStores(*statement.body);
                for (const MirStmtPtr& child : statement.statements) {
                    countStores(*child);
                }
            };
        countStores(loop);
        if (totalStores != stores) return std::nullopt;
    }
    return stores >= 2 && modulus > 0
               ? std::optional<std::int64_t>{modulus}
               : std::optional<std::int64_t>{};
}

void collectLoops(const MirStmt* statement, std::vector<const MirStmt*>& loops) {
    if (!statement) return;
    if (statement->kind == MirStmtKind::While) loops.push_back(statement);
    collectLoops(statement->thenStmt.get(), loops);
    collectLoops(statement->elseStmt.get(), loops);
    collectLoops(statement->body.get(), loops);
    for (const MirStmtPtr& child : statement->statements) {
        collectLoops(child.get(), loops);
    }
}

std::vector<RegionEffect> discoverRegionEffects(
    const MirFunction& function,
    const std::unordered_map<std::string, std::int64_t>& constants,
    const std::set<std::string>& names, std::size_t nextTemporary) {
    std::set<std::string> parameterNames;
    for (const ParameterInfo& parameter : function.params) {
        parameterNames.insert(parameter.name);
    }
    std::set<std::string> declaredNames;
    if (function.body) collectDeclaredNames(*function.body, declaredNames);
    if (std::any_of(declaredNames.begin(), declaredNames.end(),
                    [&](const std::string& name) {
                        return parameterNames.count(name) != 0 ||
                               constants.count(name) != 0;
                    }) ||
        std::any_of(function.params.begin(), function.params.end(),
                    [&](const ParameterInfo& parameter) {
                        return constants.count(parameter.name) != 0;
                    })) {
        return {};
    }
    std::vector<RegionEffect> result;
    std::vector<const MirStmt*> loops;
    collectLoops(function.body.get(), loops);
    for (const MirStmt* loop : loops) {
        for (std::size_t arrayParameter = 0;
             arrayParameter < function.params.size(); ++arrayParameter) {
            if (!function.params[arrayParameter].type.isArray()) continue;
            const std::string& array = function.params[arrayParameter].name;
            const std::optional<std::int64_t> modulus =
                consistentStoredModulus(*loop, array, constants);
            if (!modulus) continue;
            for (std::size_t offsetParameter = 0;
                 offsetParameter < function.params.size(); ++offsetParameter) {
                if (offsetParameter == arrayParameter ||
                    !function.params[offsetParameter].type.isScalar()) {
                    continue;
                }
                for (std::size_t extentParameter = 0;
                     extentParameter < function.params.size(); ++extentParameter) {
                    if (extentParameter == arrayParameter ||
                        extentParameter == offsetParameter ||
                        !function.params[extentParameter].type.isScalar()) {
                        continue;
                    }
                    modular_domain::Proof proof{
                        "array_region_postcondition", "paired_contiguous_halves",
                        "positive_power_of_two_extent", array,
                        function.params[offsetParameter].name,
                        function.params[extentParameter].name, *modulus};
                    if (!modular_domain::canReduceLoop(*loop, proof, constants, names,
                                                       nextTemporary)) {
                        continue;
                    }
                    result.push_back({function.name, arrayParameter, offsetParameter,
                                      extentParameter, std::move(proof), loop});
                }
            }
        }
    }
    return result;
}

const MirExpr* directCall(const MirStmt& statement) {
    const MirExpr* expression = nullptr;
    if (statement.kind == MirStmtKind::Eval) {
        expression = statement.expr.get();
    } else if (statement.kind == MirStmtKind::Local && statement.local.init &&
               statement.local.init->kind == MirInitKind::Expr) {
        expression = statement.local.init->expr.get();
    } else if (statement.kind == MirStmtKind::Store) {
        expression = statement.expr.get();
    }
    return expression && expression->kind == MirExprKind::Call ? expression
                                                               : nullptr;
}

std::vector<RegionFact> instantiateEffects(const MirExpr& call,
                                           const Effects& effects) {
    std::vector<RegionFact> facts;
    const auto found = effects.find(call.callee);
    if (found == effects.end()) return facts;
    for (const RegionEffect& effect : found->second) {
        const std::size_t largest = std::max(
            {effect.arrayParameter, effect.offsetParameter,
             effect.extentParameter});
        if (call.operands.size() <= largest) continue;
        std::string array;
        if (!isAddressValue(*call.operands[effect.arrayParameter], array)) continue;
        std::set<std::string> dependencies;
        collectExprReads(*call.operands[effect.offsetParameter], dependencies);
        collectExprReads(*call.operands[effect.extentParameter], dependencies);
        facts.push_back({array, exprSummary(*call.operands[effect.offsetParameter]),
                         exprSummary(*call.operands[effect.extentParameter]),
                         std::move(dependencies), -effect.proof.modulus + 1,
                         effect.proof.modulus - 1});
    }
    return facts;
}

MirExprPtr halfExtent(SourceLocation location, const std::string& extent) {
    return makeBinaryExpr(location, "/",
                          makeScalarLoad(location, extent, Type::intType()),
                          makeIntConst(location, 2));
}

MirExprPtr upperOffset(SourceLocation location, const std::string& offset,
                       const std::string& extent) {
    return makeBinaryExpr(
        location, "+", makeScalarLoad(location, offset, Type::intType()),
        halfExtent(location, extent));
}

bool containsRegion(const std::vector<RegionFact>& facts,
                    const std::string& array, const MirExpr& offset,
                    const MirExpr& extent, std::int64_t modulus) {
    const std::string offsetText = exprSummary(offset);
    const std::string extentText = exprSummary(extent);
    return std::any_of(facts.begin(), facts.end(), [&](const RegionFact& fact) {
        return fact.array == array && fact.offset == offsetText &&
               fact.extent == extentText && fact.lower >= -modulus + 1 &&
               fact.upper <= modulus - 1;
    });
}

bool hasInputPostconditions(const RegionEffect& effect,
                            const std::vector<RegionFact>& facts) {
    MirExprPtr half = halfExtent(effect.establishingLoop->loc,
                                 effect.proof.extent);
    MirExprPtr lower = makeScalarLoad(effect.establishingLoop->loc,
                                      effect.proof.offset, Type::intType());
    MirExprPtr upper = upperOffset(effect.establishingLoop->loc,
                                   effect.proof.offset, effect.proof.extent);
    return containsRegion(facts, effect.proof.array, *lower, *half,
                          effect.proof.modulus) &&
           containsRegion(facts, effect.proof.array, *upper, *half,
                          effect.proof.modulus);
}

void invalidateWrittenRegions(const MirStmt& statement,
                              std::vector<RegionFact>& facts) {
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(statement, reads, writes);
    facts.erase(std::remove_if(facts.begin(), facts.end(),
                               [&](const RegionFact& fact) {
                                   return writes.find(fact.array) != writes.end() ||
                                          std::any_of(
                                              fact.dependencies.begin(),
                                              fact.dependencies.end(),
                                              [&](const std::string& name) {
                                                  return writes.count(name) != 0;
                                              });
                               }),
                facts.end());
}

bool isTerminatingGuard(const MirStmt& statement) {
    return statement.kind == MirStmtKind::If && statement.thenStmt &&
           !statement.elseStmt && stmtTerminates(*statement.thenStmt) &&
           statement.condition && !exprHasSideEffects(*statement.condition);
}

bool annotateRegionConsumers(MirStmt& statement,
                             const std::vector<RegionEffect>& localEffects,
                             const Effects& effects,
                             std::vector<RegionFact>& facts) {
    bool changed = false;
    if (statement.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement.statements) {
            if (isTerminatingGuard(*child)) continue;
            if (const MirExpr* call = directCall(*child)) {
                std::set<std::string> addressArguments;
                for (const MirExprPtr& operand : call->operands) {
                    std::string name;
                    if (isAddressValue(*operand, name)) {
                        addressArguments.insert(std::move(name));
                    }
                }
                if (effects.count(call->callee) == 0) {
                    facts.clear();
                } else {
                    facts.erase(
                        std::remove_if(
                            facts.begin(), facts.end(),
                            [&](const RegionFact& fact) {
                                return addressArguments.count(fact.array) != 0;
                            }),
                        facts.end());
                }
                std::vector<RegionFact> produced = instantiateEffects(*call, effects);
                invalidateWrittenRegions(*child, facts);
                facts.insert(facts.end(), produced.begin(), produced.end());
                continue;
            }
            if (child->kind == MirStmtKind::While) {
                for (const RegionEffect& effect : localEffects) {
                    if (effect.establishingLoop == child.get() &&
                        hasInputPostconditions(effect, facts)) {
                        modular_domain::attachProof(*child, effect.proof);
                        changed = true;
                    }
                }
            }
            if (stmtHasCall(*child)) {
                facts.clear();
            } else if (child->kind == MirStmtKind::Block) {
                changed |= annotateRegionConsumers(*child, localEffects, effects,
                                                   facts);
            } else {
                invalidateWrittenRegions(*child, facts);
            }
        }
        return changed;
    }
    invalidateWrittenRegions(statement, facts);
    return changed;
}

bool annotateArrayRegionDomains(MirModule& module) {
    const auto constants = modular_domain::collectIntegerConstants(module);
    const auto names = modular_domain::collectModuleNames(module);
    Effects effects;
    std::size_t nextTemporary = 0;
    for (const MirFunction& function : module.functions) {
        std::vector<RegionEffect> discovered = discoverRegionEffects(
            function, constants, names, nextTemporary);
        if (!discovered.empty()) effects[function.name] = std::move(discovered);
    }

    bool changed = false;
    for (MirFunction& function : module.functions) {
        const auto found = effects.find(function.name);
        if (found == effects.end() || !function.body) continue;
        std::vector<RegionFact> facts;
        const bool functionChanged = annotateRegionConsumers(
            *function.body, found->second, effects, facts);
        if (functionChanged) {
            function.metadata["modular_domain_producer"] =
                "array-region-range-prop";
        }
        changed |= functionChanged;
    }
    return changed;
}

class ArrayRegionRangePropPass final : public MirPass {
public:
    std::string name() const override { return "array-region-range-prop"; }

    bool run(MirModule& module) override {
        return annotateArrayRegionDomains(module);
    }
};

class DivideConquerModularDomainPass final : public MirPass {
public:
    std::string name() const override {
        return "divide-conquer-modular-domain";
    }

    bool run(MirModule& module) override {
        return annotateArrayRegionDomains(module);
    }
};

class RecursiveModularRangePass final : public MirPass {
public:
    std::string name() const override { return "recursive-modular-range"; }

    bool run(MirModule& module) override {
        const bool produced = annotateArrayRegionDomains(module);
        const auto constants = modular_domain::collectIntegerConstants(module);
        auto names = modular_domain::collectModuleNames(module);
        std::size_t nextTemporary = 0;
        const bool reduced = modular_domain::reduceAttachedDomains(
            module, constants, names, nextTemporary);
        return produced || reduced;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(ArrayRegionRangePropPass)
MC_DEFINE_MIR_PASS_FACTORY(DivideConquerModularDomainPass)
MC_DEFINE_MIR_PASS_FACTORY(RecursiveModularRangePass)

}  // namespace mc::mir_detail

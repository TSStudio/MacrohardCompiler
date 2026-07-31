#include "mir_pass_support.h"

namespace mc::mir_detail {

namespace {

using Facts = std::unordered_map<std::string, bool>;

struct NonnegativeSummary {
    std::vector<bool> parameters;
    bool returnsNonnegative = false;
};

struct AnalysisState {
    const std::unordered_map<std::string, std::int64_t>& constants;
    const std::unordered_map<std::string, NonnegativeSummary>& summaries;
    const std::unordered_map<std::string, std::pair<std::size_t, std::size_t>>&
        modularMultiply;
    std::unordered_map<std::string, std::vector<bool>>* incoming = nullptr;
    std::unordered_map<std::string, std::vector<bool>>* incomingSeen = nullptr;
    bool annotate = false;
    bool allReturnsNonnegative = true;
};

bool exactInteger(const MirExpr& expr,
                  const std::unordered_map<std::string, std::int64_t>& constants,
                  std::int64_t& value) {
    if (isScalarConst(expr) && expr.type.scalar == ScalarKind::Int) {
        value = intValue(expr);
        return true;
    }
    const std::string* name = scalarLoadName(&expr);
    if (!name) return false;
    const auto found = constants.find(*name);
    if (found == constants.end()) return false;
    value = found->second;
    return true;
}

bool isKnownNonnegative(const MirExpr& expr, const Facts& facts,
                        AnalysisState& state);

void recordCallArguments(const MirExpr& expr, const Facts& facts,
                         AnalysisState& state) {
    if (!state.incoming || !state.incomingSeen ||
        expr.kind != MirExprKind::Call) {
        return;
    }
    auto incoming = state.incoming->find(expr.callee);
    auto seen = state.incomingSeen->find(expr.callee);
    if (incoming == state.incoming->end() ||
        seen == state.incomingSeen->end()) {
        return;
    }
    const std::size_t count =
        std::min(expr.operands.size(), incoming->second.size());
    for (std::size_t index = 0; index < count; ++index) {
        seen->second[index] = true;
        incoming->second[index] =
            incoming->second[index] &&
            isKnownNonnegative(*expr.operands[index], facts, state);
    }
}

bool isKnownPositive(const MirExpr& expr, const Facts& facts,
                     AnalysisState& state) {
    std::int64_t value = 0;
    if (exactInteger(expr, state.constants, value)) return value > 0;
    return isKnownNonnegative(expr, facts, state) &&
           expr.metadata.count("proven_nonzero") != 0;
}

bool isKnownNonnegative(const MirExpr& expr, const Facts& facts,
                        AnalysisState& state) {
    std::int64_t exact = 0;
    if (exactInteger(expr, state.constants, exact)) return exact >= 0;

    bool proven = false;
    const std::string* load = scalarLoadName(&expr);
    if (load) {
        const auto found = facts.find(*load);
        proven = found != facts.end() && found->second;
    } else if (expr.kind == MirExprKind::Call) {
        for (const MirExprPtr& operand : expr.operands) {
            isKnownNonnegative(*operand, facts, state);
        }
        recordCallArguments(expr, facts, state);
        const auto multiply = state.modularMultiply.find(expr.callee);
        if (multiply != state.modularMultiply.end() &&
            multiply->second.first < expr.operands.size() &&
            multiply->second.second < expr.operands.size()) {
            proven =
                isKnownNonnegative(
                    *expr.operands[multiply->second.first], facts, state) &&
                isKnownNonnegative(
                    *expr.operands[multiply->second.second], facts, state);
        } else {
            const auto summary = state.summaries.find(expr.callee);
            proven = summary != state.summaries.end() &&
                     summary->second.returnsNonnegative;
        }
    } else if (expr.kind == MirExprKind::WideMulMod &&
               expr.operands.size() == 3) {
        proven = isKnownNonnegative(*expr.operands[0], facts, state) &&
                 isKnownNonnegative(*expr.operands[1], facts, state) &&
                 isKnownPositive(*expr.operands[2], facts, state);
    } else if (expr.kind == MirExprKind::Select &&
               expr.operands.size() == 3) {
        proven = isKnownNonnegative(*expr.operands[1], facts, state) &&
                 isKnownNonnegative(*expr.operands[2], facts, state);
    } else if (expr.kind == MirExprKind::Unary &&
               expr.operands.size() == 1) {
        proven = expr.op == "+" &&
                 isKnownNonnegative(*expr.operands[0], facts, state);
        proven = proven || expr.op == "!";
    } else if (expr.kind == MirExprKind::Binary &&
               expr.operands.size() == 2) {
        const bool lhs =
            isKnownNonnegative(*expr.operands[0], facts, state);
        const bool rhs =
            isKnownNonnegative(*expr.operands[1], facts, state);
        if (expr.op == "+" || expr.op == "*") {
            // Signed overflow is undefined in the source language. Therefore a
            // defined product or sum of nonnegative operands stays nonnegative.
            proven = lhs && rhs;
        } else if (expr.op == "/") {
            // A defined division has a nonzero divisor. A nonnegative divisor
            // therefore preserves the sign of a nonnegative dividend.
            proven = lhs && rhs;
        } else if (expr.op == "%") {
            // The C-family remainder has the sign of its dividend. Division by
            // zero is outside the set of defined executions.
            proven = lhs;
        } else if (expr.op == "&") {
            std::int64_t mask = 0;
            proven =
                exactInteger(*expr.operands[1], state.constants, mask) &&
                mask >= 0;
        } else if (expr.op == ">>") {
            proven = lhs && rhs;
        } else if (expr.op == "==" || expr.op == "!=" || expr.op == "<" ||
                   expr.op == "<=" || expr.op == ">" || expr.op == ">=" ||
                   expr.op == "&&" || expr.op == "||") {
            proven = true;
        }
    }

    if (state.annotate && proven) {
        const_cast<MirExpr&>(expr).metadata["proven_nonnegative"] = "true";
    }
    return proven;
}

Facts intersectFacts(const Facts& lhs, const Facts& rhs) {
    Facts result;
    for (const auto& [name, value] : lhs) {
        const auto found = rhs.find(name);
        result[name] =
            value && found != rhs.end() && found->second;
    }
    return result;
}

void analyzeStatement(MirStmt& stmt, Facts& facts, AnalysisState& state);

void analyzeBlock(MirStmt& block, Facts& facts, AnalysisState& state) {
    for (MirStmtPtr& child : block.statements) {
        analyzeStatement(*child, facts, state);
    }
}

void analyzeInit(MirInit& init, const Facts& facts, AnalysisState& state) {
    if (init.expr) isKnownNonnegative(*init.expr, facts, state);
    for (MirInitPtr& child : init.children) {
        analyzeInit(*child, facts, state);
    }
}

void analyzeExpressionFields(MirStmt& stmt, const Facts& facts,
                             AnalysisState& state) {
    if (stmt.local.init) analyzeInit(*stmt.local.init, facts, state);
    if (stmt.address) {
        for (MirExprPtr& index : stmt.address->indices) {
            isKnownNonnegative(*index, facts, state);
        }
    }
    if (stmt.sourceAddress) {
        for (MirExprPtr& index : stmt.sourceAddress->indices) {
            isKnownNonnegative(*index, facts, state);
        }
    }
    if (stmt.coefficientAddress) {
        for (MirExprPtr& index : stmt.coefficientAddress->indices) {
            isKnownNonnegative(*index, facts, state);
        }
    }
    if (stmt.expr) isKnownNonnegative(*stmt.expr, facts, state);
    if (stmt.secondaryExpr) {
        isKnownNonnegative(*stmt.secondaryExpr, facts, state);
    }
    if (stmt.condition) isKnownNonnegative(*stmt.condition, facts, state);
    for (MirExprPtr& operand : stmt.operands) {
        isKnownNonnegative(*operand, facts, state);
    }
}

void analyzeStatement(MirStmt& stmt, Facts& facts, AnalysisState& state) {
    analyzeExpressionFields(stmt, facts, state);
    if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar()) {
        facts[stmt.local.name] =
            stmt.local.init && stmt.local.init->expr &&
            isKnownNonnegative(*stmt.local.init->expr, facts, state);
    } else if (stmt.kind == MirStmtKind::Store && stmt.address &&
               stmt.address->indices.empty()) {
        facts[stmt.address->name] =
            stmt.expr && isKnownNonnegative(*stmt.expr, facts, state);
    } else if (stmt.kind == MirStmtKind::Return && stmt.expr) {
        state.allReturnsNonnegative =
            state.allReturnsNonnegative &&
            isKnownNonnegative(*stmt.expr, facts, state);
    } else if (stmt.kind == MirStmtKind::If) {
        Facts thenFacts = facts;
        Facts elseFacts = facts;
        if (stmt.thenStmt) {
            analyzeStatement(*stmt.thenStmt, thenFacts, state);
        }
        if (stmt.elseStmt) {
            analyzeStatement(*stmt.elseStmt, elseFacts, state);
        }
        facts = intersectFacts(thenFacts, elseFacts);
    } else if (stmt.kind == MirStmtKind::While && stmt.body) {
        Facts bodyFacts = facts;
        analyzeStatement(*stmt.body, bodyFacts, state);
        facts = intersectFacts(facts, bodyFacts);
    } else if (stmt.kind == MirStmtKind::Block) {
        analyzeBlock(stmt, facts, state);
    }
}

std::unordered_map<std::string, std::int64_t> constantGlobals(
    const MirModule& module) {
    std::unordered_map<std::string, std::int64_t> result;
    for (const MirDecl& global : module.globals) {
        if (!global.isConst || !global.type.isScalar() || !global.init ||
            !global.init->expr || !isScalarConst(*global.init->expr) ||
            global.type.scalar != ScalarKind::Int) {
            continue;
        }
        result[global.name] = intValue(*global.init->expr);
    }
    return result;
}

std::unordered_map<std::string, std::pair<std::size_t, std::size_t>>
modularMultiplyFunctions(const MirModule& module) {
    std::unordered_map<std::string, std::pair<std::size_t, std::size_t>>
        result;
    for (const MirFunction& function : module.functions) {
        const auto lhs = function.metadata.find("modular_multiplicand_index");
        const auto rhs = function.metadata.find("modular_multiplier_index");
        if (function.metadata.count("modular_multiply_proof") == 0 ||
            lhs == function.metadata.end() ||
            rhs == function.metadata.end()) {
            continue;
        }
        result[function.name] = {
            static_cast<std::size_t>(parseInt(lhs->second)),
            static_cast<std::size_t>(parseInt(rhs->second))};
    }
    return result;
}

class NonnegativeRangePropPass final : public MirPass {
public:
    std::string name() const override { return "nonnegative-range-prop"; }

    bool run(MirModule& module) override {
        const auto constants = constantGlobals(module);
        const auto modularMultiply = modularMultiplyFunctions(module);
        std::unordered_map<std::string, NonnegativeSummary> summaries;
        for (const MirFunction& function : module.functions) {
            NonnegativeSummary summary;
            summary.parameters.resize(function.params.size(), false);
            for (std::size_t index = 0; index < function.params.size(); ++index) {
                summary.parameters[index] =
                    function.params[index].type.scalar == ScalarKind::Int &&
                    function.params[index].type.isScalar();
            }
            summary.returnsNonnegative =
                function.returnType.scalar == ScalarKind::Int &&
                function.returnType.isScalar();
            summaries[function.name] = std::move(summary);
        }

        bool changed = true;
        while (changed) {
            changed = false;
            std::unordered_map<std::string, std::vector<bool>> incoming;
            std::unordered_map<std::string, std::vector<bool>> seen;
            for (const MirFunction& function : module.functions) {
                incoming[function.name] =
                    std::vector<bool>(function.params.size(), true);
                seen[function.name] =
                    std::vector<bool>(function.params.size(), false);
            }

            std::unordered_map<std::string, bool> returns;
            for (MirFunction& function : module.functions) {
                Facts facts;
                const NonnegativeSummary& summary = summaries.at(function.name);
                for (std::size_t index = 0; index < function.params.size();
                     ++index) {
                    facts[function.params[index].name] =
                        summary.parameters[index];
                }
                AnalysisState state{constants, summaries, modularMultiply,
                                    &incoming, &seen, false, true};
                if (function.body) {
                    analyzeStatement(*function.body, facts, state);
                }
                returns[function.name] = state.allReturnsNonnegative;
            }

            for (MirFunction& function : module.functions) {
                NonnegativeSummary& summary = summaries.at(function.name);
                for (std::size_t index = 0; index < summary.parameters.size();
                     ++index) {
                    const bool valid =
                        seen[function.name][index] &&
                        incoming[function.name][index];
                    if (summary.parameters[index] && !valid) {
                        summary.parameters[index] = false;
                        changed = true;
                    }
                }
                if (summary.returnsNonnegative && !returns[function.name]) {
                    summary.returnsNonnegative = false;
                    changed = true;
                }
            }
        }

        bool annotated = false;
        for (MirFunction& function : module.functions) {
            Facts facts;
            const NonnegativeSummary& summary = summaries.at(function.name);
            for (std::size_t index = 0; index < function.params.size(); ++index) {
                facts[function.params[index].name] = summary.parameters[index];
                if (summary.parameters[index]) {
                    function.metadata["nonnegative_parameter_" +
                                      std::to_string(index)] = "true";
                    annotated = true;
                }
            }
            if (summary.returnsNonnegative) {
                function.metadata["nonnegative_return"] = "true";
                annotated = true;
            }
            AnalysisState state{constants, summaries, modularMultiply,
                                nullptr, nullptr, true, true};
            if (function.body) analyzeStatement(*function.body, facts, state);
        }
        return annotated;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(NonnegativeRangePropPass)

}  // namespace mc::mir_detail

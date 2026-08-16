#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

bool zeroInitializer(const MirInit& init) {
    if (init.kind == MirInitKind::Expr) {
        return init.expr && isScalarConst(*init.expr) && isZero(*init.expr);
    }
    return std::all_of(init.children.begin(), init.children.end(),
                       [](const MirInitPtr& child) {
                           return child && zeroInitializer(*child);
                       });
}

bool expressionUsesObject(const MirExpr* expr, const std::string& object) {
    if (!expr) return false;
    if (expr->address && expr->address->name == object &&
        (expr->kind == MirExprKind::Load ||
         expr->kind == MirExprKind::Address)) {
        return true;
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            if (expressionUsesObject(index.get(), object)) return true;
        }
    }
    return std::any_of(expr->operands.begin(), expr->operands.end(),
                       [&](const MirExprPtr& operand) {
                           return expressionUsesObject(operand.get(), object);
                       });
}

bool initializerUsesObject(const MirInit* init, const std::string& object) {
    if (!init) return false;
    if (expressionUsesObject(init->expr.get(), object)) return true;
    return std::any_of(init->children.begin(), init->children.end(),
                       [&](const MirInitPtr& child) {
                           return initializerUsesObject(child.get(), object);
                       });
}

bool addressIndicesUseObject(const MirAddress* address,
                             const std::string& object) {
    if (!address) return false;
    return std::any_of(address->indices.begin(), address->indices.end(),
                       [&](const MirExprPtr& index) {
                           return expressionUsesObject(index.get(), object);
                       });
}

bool statementUsesObject(const MirStmt& stmt, const std::string& object) {
    if (stmt.kind == MirStmtKind::Store && stmt.address &&
        stmt.address->name == object) {
        return true;
    }
    if ((stmt.address && stmt.address->name == object) ||
        (stmt.sourceAddress && stmt.sourceAddress->name == object) ||
        (stmt.coefficientAddress && stmt.coefficientAddress->name == object)) {
        return true;
    }
    if (addressIndicesUseObject(stmt.address.get(), object) ||
        addressIndicesUseObject(stmt.sourceAddress.get(), object) ||
        addressIndicesUseObject(stmt.coefficientAddress.get(), object) ||
        initializerUsesObject(stmt.local.init.get(), object) ||
        expressionUsesObject(stmt.expr.get(), object) ||
        expressionUsesObject(stmt.secondaryExpr.get(), object) ||
        expressionUsesObject(stmt.condition.get(), object)) {
        return true;
    }
    for (const MirExprPtr& operand : stmt.operands) {
        if (expressionUsesObject(operand.get(), object)) return true;
    }
    for (const ParameterInfo& capture : stmt.captures) {
        if (capture.name == object) return true;
    }
    if (stmt.thenStmt && statementUsesObject(*stmt.thenStmt, object)) return true;
    if (stmt.elseStmt && statementUsesObject(*stmt.elseStmt, object)) return true;
    if (stmt.body && statementUsesObject(*stmt.body, object)) return true;
    return std::any_of(stmt.statements.begin(), stmt.statements.end(),
                       [&](const MirStmtPtr& child) {
                           return statementUsesObject(*child, object);
                       });
}

void collectObjectLoadAddresses(const MirExpr* expr, const std::string& object,
                                std::vector<const MirAddress*>& loads,
                                bool& escapes) {
    if (!expr) return;
    if (expr->address && expr->address->name == object) {
        if (expr->kind == MirExprKind::Load) {
            loads.push_back(expr->address.get());
        } else if (expr->kind == MirExprKind::Address) {
            escapes = true;
        }
    }
    if (expr->address) {
        for (const MirExprPtr& index : expr->address->indices) {
            collectObjectLoadAddresses(index.get(), object, loads, escapes);
        }
    }
    for (const MirExprPtr& operand : expr->operands) {
        collectObjectLoadAddresses(operand.get(), object, loads, escapes);
    }
}

bool constantIndex(const MirAddress& address, std::int64_t& index) {
    if (address.indices.size() != 1 || !isScalarConst(*address.indices[0])) {
        return false;
    }
    index = intValue(*address.indices[0]);
    return true;
}

bool safeLoopLoad(const MirAddress& address, const std::string& induction,
                  std::int64_t lower, std::int64_t coveredPrefix,
                  bool wroteCurrent) {
    if (address.indices.size() != 1) return false;
    std::int64_t coefficient = 0;
    std::int64_t offset = 0;
    if (affineInductionIndex(*address.indices[0], induction, coefficient,
                             offset)) {
        if (coefficient == 0) return offset >= 0 && offset < coveredPrefix;
        if (coefficient != 1) return false;
        if (offset == 0) return wroteCurrent;
        return offset < 0 && lower + offset >= 0 &&
               lower + offset < coveredPrefix;
    }
    if (!isScalarConst(*address.indices[0])) return false;
    const std::int64_t index = intValue(*address.indices[0]);
    return index >= 0 && index < coveredPrefix;
}

bool inspectLoopExpression(const MirExpr* expr, const std::string& object,
                           const std::string& induction, std::int64_t lower,
                           std::int64_t coveredPrefix, bool wroteCurrent) {
    std::vector<const MirAddress*> loads;
    bool escapes = false;
    collectObjectLoadAddresses(expr, object, loads, escapes);
    if (escapes) return false;
    return std::all_of(loads.begin(), loads.end(), [&](const MirAddress* load) {
        return safeLoopLoad(*load, induction, lower, coveredPrefix,
                            wroteCurrent);
    });
}

bool inspectLoopInitializer(const MirInit* initializer,
                            const std::string& object,
                            const std::string& induction, std::int64_t lower,
                            std::int64_t coveredPrefix, bool wroteCurrent) {
    if (!initializer) return true;
    if (!inspectLoopExpression(initializer->expr.get(), object, induction, lower,
                               coveredPrefix, wroteCurrent)) {
        return false;
    }
    return std::all_of(
        initializer->children.begin(), initializer->children.end(),
        [&](const MirInitPtr& child) {
            return inspectLoopInitializer(child.get(), object, induction, lower,
                                          coveredPrefix, wroteCurrent);
        });
}

bool inspectCanonicalCoverLoop(const MirStmt& loop, const std::string& object,
                               std::int64_t coveredPrefix,
                               std::int64_t objectSize,
                               std::int64_t& newPrefix) {
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.body->kind != MirStmtKind::Block ||
        loop.metadata.count("canonical") == 0 ||
        loop.metadata.at("canonical") != "true" ||
        loop.metadata.count("induction") == 0 ||
        loop.metadata.count("lower") == 0 ||
        loop.metadata.count("upper") == 0 ||
        loop.metadata.count("step") == 0 ||
        loop.metadata.count("bound_op") == 0 ||
        loop.metadata.at("bound_op") != "<") {
        return false;
    }

    std::int64_t lower = 0;
    std::int64_t upper = 0;
    std::int64_t step = 0;
    if (!parseExactInt(loop.metadata.at("lower"), lower) ||
        !parseExactInt(loop.metadata.at("upper"), upper) ||
        !parseExactInt(loop.metadata.at("step"), step) || step != 1 ||
        lower < 0 || lower > upper || upper > objectSize ||
        coveredPrefix < lower) {
        return false;
    }

    const std::string& induction = loop.metadata.at("induction");
    bool wroteCurrent = false;
    for (const MirStmtPtr& statement : loop.body->statements) {
        if (statement->kind == MirStmtKind::Nop) continue;
        if (statement->kind == MirStmtKind::Store && statement->address) {
            if (!inspectLoopExpression(statement->expr.get(), object, induction,
                                       lower, coveredPrefix, wroteCurrent)) {
                return false;
            }
            for (const MirExprPtr& index : statement->address->indices) {
                if (!inspectLoopExpression(index.get(), object, induction, lower,
                                           coveredPrefix, wroteCurrent)) {
                    return false;
                }
            }
            if (statement->address->name != object) continue;
            if (statement->address->indices.size() != 1) return false;
            std::int64_t coefficient = 0;
            std::int64_t offset = 0;
            if (!affineInductionIndex(*statement->address->indices[0], induction,
                                      coefficient, offset) ||
                coefficient != 1 || offset != 0 || wroteCurrent) {
                return false;
            }
            wroteCurrent = true;
            continue;
        }
        if (statement->kind == MirStmtKind::Local) {
            if (!inspectLoopInitializer(statement->local.init.get(), object,
                                        induction, lower, coveredPrefix,
                                        wroteCurrent)) {
                return false;
            }
            continue;
        }
        if (statement->kind == MirStmtKind::Eval) {
            if (!inspectLoopExpression(statement->expr.get(), object, induction,
                                       lower, coveredPrefix, wroteCurrent)) {
                return false;
            }
            continue;
        }
        if (statementUsesObject(*statement, object)) return false;
    }
    if (!wroteCurrent) return false;
    newPrefix = upper;
    return true;
}

bool declaresObject(const MirStmt& statement, const std::string& object) {
    if (statement.kind == MirStmtKind::Local &&
        statement.local.name == object) {
        return true;
    }
    if (statement.thenStmt && declaresObject(*statement.thenStmt, object)) {
        return true;
    }
    if (statement.elseStmt && declaresObject(*statement.elseStmt, object)) {
        return true;
    }
    if (statement.body && declaresObject(*statement.body, object)) return true;
    return std::any_of(statement.statements.begin(), statement.statements.end(),
                       [&](const MirStmtPtr& child) {
                           return declaresObject(*child, object);
                       });
}

bool advanceCoverage(const MirStmt& statement, const std::string& object,
                     std::int64_t objectSize,
                     std::int64_t& coveredPrefix) {
    if (statement.kind == MirStmtKind::Nop) return true;
    if (statement.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : statement.statements) {
            if (coveredPrefix == objectSize) return true;
            if (!advanceCoverage(*child, object, objectSize, coveredPrefix)) {
                return false;
            }
        }
        return true;
    }
    if (statement.kind == MirStmtKind::Local &&
        statement.local.name == object) {
        return false;
    }
    if (statement.kind == MirStmtKind::Store && statement.address) {
        if (expressionUsesObject(statement.expr.get(), object) ||
            addressIndicesUseObject(statement.address.get(), object)) {
            return false;
        }
        if (statement.address->name != object) return true;
        std::int64_t element = 0;
        if (!constantIndex(*statement.address, element)) return false;
        if (element == coveredPrefix) {
            ++coveredPrefix;
        } else if (element < 0 || element > coveredPrefix) {
            return false;
        }
        return true;
    }
    std::int64_t afterLoop = coveredPrefix;
    if (inspectCanonicalCoverLoop(statement, object, coveredPrefix, objectSize,
                                  afterLoop)) {
        coveredPrefix = afterLoop;
        return true;
    }
    return !statementUsesObject(statement, object);
}

bool removeDeadZeroInitializer(MirStmt& block, std::size_t localIndex) {
    MirStmt& local = *block.statements[localIndex];
    if (local.kind != MirStmtKind::Local || !local.local.type.isArray() ||
        local.local.type.dims.size() != 1 || local.local.type.dims[0] <= 0 ||
        !local.local.init || !zeroInitializer(*local.local.init)) {
        return false;
    }

    const std::string& object = local.local.name;
    const std::int64_t objectSize = local.local.type.dims[0];
    std::int64_t coveredPrefix = 0;
    for (std::size_t index = localIndex + 1;
         index < block.statements.size() && coveredPrefix < objectSize; ++index) {
        if (!advanceCoverage(*block.statements[index], object, objectSize,
                             coveredPrefix)) {
            return false;
        }
    }

    if (coveredPrefix != objectSize) return false;
    local.local.init.reset();
    local.local.metadata["dead_zero_initializer"] =
        "complete_write_before_read";
    return true;
}

using IntegerConstants = std::unordered_map<std::string, std::int64_t>;

bool evaluateInteger(const MirExpr& expr, const IntegerConstants& constants,
                     const IntegerConstants& bindings,
                     std::int64_t& result) {
    if (isScalarConst(expr)) {
        result = intValue(expr);
        return true;
    }
    if (expr.kind == MirExprKind::Load && expr.address &&
        expr.address->indices.empty()) {
        auto local = bindings.find(expr.address->name);
        if (local != bindings.end()) {
            result = local->second;
            return true;
        }
        auto global = constants.find(expr.address->name);
        if (global != constants.end()) {
            result = global->second;
            return true;
        }
        return false;
    }
    if (expr.kind == MirExprKind::Unary && expr.operands.size() == 1) {
        std::int64_t operand = 0;
        if (!evaluateInteger(*expr.operands[0], constants, bindings, operand)) {
            return false;
        }
        if (expr.op == "+") {
            result = operand;
            return true;
        }
        if (expr.op == "-") {
            if (operand == std::numeric_limits<std::int64_t>::min()) return false;
            result = -operand;
            return true;
        }
        return false;
    }
    if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) {
        return false;
    }
    std::int64_t lhs = 0;
    std::int64_t rhs = 0;
    if (!evaluateInteger(*expr.operands[0], constants, bindings, lhs) ||
        !evaluateInteger(*expr.operands[1], constants, bindings, rhs)) {
        return false;
    }
    if (expr.op == "+") {
        const __int128 value = static_cast<__int128>(lhs) + rhs;
        if (value < std::numeric_limits<std::int64_t>::min() ||
            value > std::numeric_limits<std::int64_t>::max()) {
            return false;
        }
        result = static_cast<std::int64_t>(value);
        return true;
    }
    if (expr.op == "-") {
        const __int128 value = static_cast<__int128>(lhs) - rhs;
        if (value < std::numeric_limits<std::int64_t>::min() ||
            value > std::numeric_limits<std::int64_t>::max()) {
            return false;
        }
        result = static_cast<std::int64_t>(value);
        return true;
    }
    if (expr.op == "*") {
        const __int128 value = static_cast<__int128>(lhs) * rhs;
        if (value < std::numeric_limits<std::int64_t>::min() ||
            value > std::numeric_limits<std::int64_t>::max()) {
            return false;
        }
        result = static_cast<std::int64_t>(value);
        return true;
    }
    if (expr.op == "/" && rhs != 0) {
        if (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1) {
            return false;
        }
        result = lhs / rhs;
        return true;
    }
    if (expr.op == "%" && rhs != 0) {
        if (lhs == std::numeric_limits<std::int64_t>::min() && rhs == -1) {
            return false;
        }
        result = lhs % rhs;
        return true;
    }
    return false;
}

class InitialValueDemand {
public:
    InitialValueDemand(std::string object, std::size_t size,
                       const IntegerConstants& constants)
        : object_(std::move(object)),
          constants_(constants),
          required_(size, false) {}

    void analyze(const MirStmt& statement, std::vector<bool>& written) {
        switch (statement.kind) {
            case MirStmtKind::Nop:
            case MirStmtKind::Break:
            case MirStmtKind::Continue:
                return;
            case MirStmtKind::Local:
                analyzeInitializer(statement.local.init.get(), written);
                return;
            case MirStmtKind::Store:
                analyzeAddressIndices(statement.address.get(), written);
                analyzeExpression(statement.expr.get(), written);
                if (statement.address && statement.address->name == object_) {
                    markWritten(*statement.address, written);
                }
                return;
            case MirStmtKind::Eval:
            case MirStmtKind::Return:
                analyzeExpression(statement.expr.get(), written);
                return;
            case MirStmtKind::If:
                analyzeExpression(statement.condition.get(), written);
                analyzeIf(statement, written);
                return;
            case MirStmtKind::While:
                analyzeLoop(statement, written);
                return;
            case MirStmtKind::Block:
                for (const MirStmtPtr& child : statement.statements) {
                    analyze(*child, written);
                }
                return;
            case MirStmtKind::VectorMulAdd:
            case MirStmtKind::VectorFill:
            case MirStmtKind::VectorAxpy:
            case MirStmtKind::VectorDivAdd:
            case MirStmtKind::ParallelFor:
                analyzeSpecialStatement(statement, written);
                return;
        }
    }

    const std::vector<bool>& required() const { return required_; }

private:
    std::string object_;
    const IntegerConstants& constants_;
    IntegerConstants bindings_;
    std::vector<bool> required_;

    void requireUnknown(const std::vector<bool>& written) {
        for (std::size_t index = 0; index < required_.size(); ++index) {
            if (!written[index]) required_[index] = true;
        }
    }

    bool indexOf(const MirAddress& address, std::size_t& index) const {
        if (address.indices.size() != 1) return false;
        std::int64_t value = 0;
        if (!evaluateInteger(*address.indices[0], constants_, bindings_, value) ||
            value < 0 ||
            static_cast<std::uint64_t>(value) >= required_.size()) {
            return false;
        }
        index = static_cast<std::size_t>(value);
        return true;
    }

    void requireLoad(const MirAddress& address,
                     const std::vector<bool>& written) {
        std::size_t index = 0;
        if (!indexOf(address, index)) {
            requireUnknown(written);
            return;
        }
        if (!written[index]) required_[index] = true;
    }

    void markWritten(const MirAddress& address, std::vector<bool>& written) {
        std::size_t index = 0;
        if (indexOf(address, index)) written[index] = true;
    }

    void analyzeAddressIndices(const MirAddress* address,
                               std::vector<bool>& written) {
        if (!address) return;
        for (const MirExprPtr& index : address->indices) {
            analyzeExpression(index.get(), written);
        }
    }

    void analyzeExpression(const MirExpr* expression,
                           std::vector<bool>& written) {
        if (!expression) return;
        analyzeAddressIndices(expression->address.get(), written);
        for (const MirExprPtr& operand : expression->operands) {
            analyzeExpression(operand.get(), written);
        }
        if (!expression->address || expression->address->name != object_) return;
        if (expression->kind == MirExprKind::Load) {
            requireLoad(*expression->address, written);
        } else if (expression->kind == MirExprKind::Address) {
            requireUnknown(written);
        }
    }

    void analyzeInitializer(const MirInit* initializer,
                            std::vector<bool>& written) {
        if (!initializer) return;
        analyzeExpression(initializer->expr.get(), written);
        for (const MirInitPtr& child : initializer->children) {
            analyzeInitializer(child.get(), written);
        }
    }

    void analyzeIf(const MirStmt& statement, std::vector<bool>& written) {
        std::vector<bool> thenWritten = written;
        std::vector<bool> elseWritten = written;
        if (statement.thenStmt) analyze(*statement.thenStmt, thenWritten);
        if (statement.elseStmt) analyze(*statement.elseStmt, elseWritten);
        for (std::size_t index = 0; index < written.size(); ++index) {
            written[index] = thenWritten[index] && elseWritten[index];
        }
    }

    bool exactLoopRange(const MirStmt& loop, std::int64_t& lower,
                        std::int64_t& upper, std::int64_t& step,
                        std::string& induction) const {
        if (loop.metadata.count("canonical") == 0 ||
            loop.metadata.at("canonical") != "true" ||
            loop.metadata.count("bound_op") == 0 ||
            loop.metadata.at("bound_op") != "<" ||
            loop.metadata.count("lower") == 0 ||
            loop.metadata.count("upper") == 0 ||
            loop.metadata.count("step") == 0 ||
            loop.metadata.count("induction") == 0 ||
            stmtHasBreakOrContinue(*loop.body)) {
            return false;
        }
        auto parseBound = [&](const std::string& text, std::int64_t& value) {
            if (parseExactInt(text, value)) return true;
            auto found = constants_.find(text);
            if (found == constants_.end()) return false;
            value = found->second;
            return true;
        };
        if (!parseBound(loop.metadata.at("lower"), lower) ||
            !parseBound(loop.metadata.at("upper"), upper) ||
            !parseExactInt(loop.metadata.at("step"), step) || step <= 0 ||
            lower > upper ||
            (static_cast<__int128>(upper) - lower) / step > 4096) {
            return false;
        }
        induction = loop.metadata.at("induction");
        return true;
    }

    void analyzeLoop(const MirStmt& loop, std::vector<bool>& written) {
        analyzeExpression(loop.condition.get(), written);
        if (!loop.body) return;
        std::int64_t lower = 0;
        std::int64_t upper = 0;
        std::int64_t step = 0;
        std::string induction;
        if (exactLoopRange(loop, lower, upper, step, induction)) {
            auto previous = bindings_.find(induction);
            const bool hadPrevious = previous != bindings_.end();
            const std::int64_t previousValue =
                hadPrevious ? previous->second : std::int64_t{0};
            for (std::int64_t value = lower; value < upper; value += step) {
                bindings_[induction] = value;
                analyze(*loop.body, written);
            }
            if (hadPrevious) {
                bindings_[induction] = previousValue;
            } else {
                bindings_.erase(induction);
            }
            return;
        }

        std::vector<bool> bodyWritten = written;
        analyze(*loop.body, bodyWritten);
    }

    void analyzeSpecialStatement(const MirStmt& statement,
                                 std::vector<bool>& written) {
        analyzeAddressIndices(statement.address.get(), written);
        analyzeAddressIndices(statement.sourceAddress.get(), written);
        analyzeAddressIndices(statement.coefficientAddress.get(), written);
        analyzeExpression(statement.expr.get(), written);
        analyzeExpression(statement.secondaryExpr.get(), written);
        analyzeExpression(statement.condition.get(), written);
        for (const MirExprPtr& operand : statement.operands) {
            analyzeExpression(operand.get(), written);
        }
        if ((statement.address && statement.address->name == object_) ||
            (statement.sourceAddress &&
             statement.sourceAddress->name == object_) ||
            (statement.coefficientAddress &&
             statement.coefficientAddress->name == object_)) {
            requireUnknown(written);
        }
        for (const ParameterInfo& capture : statement.captures) {
            if (capture.name == object_) requireUnknown(written);
        }
    }
};

std::string encodeRequiredRanges(const std::vector<bool>& required) {
    std::string result;
    for (std::size_t begin = 0; begin < required.size();) {
        if (!required[begin]) {
            ++begin;
            continue;
        }
        std::size_t end = begin + 1;
        while (end < required.size() && required[end]) ++end;
        if (!result.empty()) result += ",";
        result += std::to_string(begin) + ":" + std::to_string(end);
        begin = end;
    }
    return result;
}

bool narrowZeroInitializer(MirStmt& block, std::size_t localIndex,
                           const IntegerConstants& constants) {
    MirStmt& local = *block.statements[localIndex];
    if (local.kind != MirStmtKind::Local || !local.local.type.isArray() ||
        local.local.type.dims.size() != 1 || local.local.type.dims[0] <= 0 ||
        local.local.type.dims[0] > 65536 || !local.local.init ||
        !zeroInitializer(*local.local.init)) {
        return false;
    }

    const std::size_t size =
        static_cast<std::size_t>(local.local.type.dims.front());
    for (std::size_t index = localIndex + 1; index < block.statements.size();
         ++index) {
        if (declaresObject(*block.statements[index], local.local.name)) {
            return false;
        }
    }
    InitialValueDemand demand(local.local.name, size, constants);
    std::vector<bool> written(size, false);
    for (std::size_t index = localIndex + 1; index < block.statements.size();
         ++index) {
        demand.analyze(*block.statements[index], written);
    }
    const std::vector<bool>& required = demand.required();
    const std::size_t requiredCount =
        static_cast<std::size_t>(std::count(required.begin(), required.end(),
                                            true));
    if (requiredCount == size) return false;
    if (requiredCount == 0) {
        local.local.init.reset();
        local.local.metadata["dead_zero_initializer"] =
            "no_read_before_definite_write";
        return true;
    }

    const std::string ranges = encodeRequiredRanges(required);
    const std::size_t rangeCount =
        static_cast<std::size_t>(std::count(ranges.begin(), ranges.end(), ',')) +
        1;
    if (rangeCount > 8) return false;
    local.local.metadata["zero_init_ranges"] = ranges;
    local.local.metadata["zero_init_elided_elements"] =
        std::to_string(size - requiredCount);
    return true;
}

bool sinkAcrossEarlyExit(MirStmt& block) {
    if (block.kind != MirStmtKind::Block) return false;
    bool changed = false;
    for (std::size_t first = 0; first < block.statements.size();) {
        if (block.statements[first]->kind != MirStmtKind::Local ||
            !block.statements[first]->local.type.isArray() ||
            !block.statements[first]->local.init ||
            !zeroInitializer(*block.statements[first]->local.init)) {
            ++first;
            continue;
        }
        std::size_t end = first;
        std::set<std::string> names;
        while (end < block.statements.size()) {
            const MirStmt& candidate = *block.statements[end];
            if (candidate.kind == MirStmtKind::Nop) {
                ++end;
                continue;
            }
            if (candidate.kind != MirStmtKind::Local ||
                !candidate.local.type.isArray() || !candidate.local.init ||
                !zeroInitializer(*candidate.local.init)) {
                break;
            }
            names.insert(candidate.local.name);
            ++end;
        }
        if (end >= block.statements.size()) break;
        MirStmt& guard = *block.statements[end];
        if (guard.kind != MirStmtKind::If || !guard.condition || guard.elseStmt ||
            !guard.thenStmt || !stmtTerminates(*guard.thenStmt)) {
            first = end + 1;
            continue;
        }
        std::set<std::string> reads;
        collectExprReads(*guard.condition, reads);
        bool referenced =
            std::any_of(names.begin(), names.end(), [&](const std::string& name) {
                return reads.count(name) != 0 ||
                       statementUsesObject(*guard.thenStmt, name);
            });
        if (referenced) {
            first = end + 1;
            continue;
        }

        std::vector<MirStmtPtr> moved;
        for (std::size_t index = first; index < end;) {
            if (block.statements[index]->kind == MirStmtKind::Local) {
                block.statements[index]->local.metadata["initializer_sunk"] =
                    "after_terminating_guard";
                moved.push_back(std::move(block.statements[index]));
                block.statements.erase(block.statements.begin() +
                                       static_cast<std::ptrdiff_t>(index));
                --end;
            } else {
                ++index;
            }
        }
        block.statements.insert(
            block.statements.begin() + static_cast<std::ptrdiff_t>(end + 1),
            std::make_move_iterator(moved.begin()),
            std::make_move_iterator(moved.end()));
        changed = true;
        first = end + 1 + moved.size();
    }
    return changed;
}

bool optimizeBlock(MirStmt& block, const IntegerConstants& constants) {
    bool changed = false;
    if (block.kind == MirStmtKind::Block) {
        changed |= sinkAcrossEarlyExit(block);
        for (std::size_t index = 0; index < block.statements.size(); ++index) {
            if (!removeDeadZeroInitializer(block, index)) {
                changed |= narrowZeroInitializer(block, index, constants);
            } else {
                changed = true;
            }
        }
    }
    if (block.thenStmt) changed |= optimizeBlock(*block.thenStmt, constants);
    if (block.elseStmt) changed |= optimizeBlock(*block.elseStmt, constants);
    if (block.body) changed |= optimizeBlock(*block.body, constants);
    for (MirStmtPtr& child : block.statements) {
        changed |= optimizeBlock(*child, constants);
    }
    return changed;
}

class LocalArrayInitPass final : public MirPass {
public:
    std::string name() const override { return "local-array-init"; }

    bool run(MirModule& module) override {
        bool changed = false;
        IntegerConstants constants;
        for (const MirDecl& global : module.globals) {
            if (global.isConst && global.type.isScalar() &&
                global.type.scalar == ScalarKind::Int && global.init &&
                global.init->kind == MirInitKind::Expr && global.init->expr &&
                isScalarConst(*global.init->expr)) {
                constants.emplace(global.name, intValue(*global.init->expr));
            }
        }
        for (MirFunction& function : module.functions) {
            if (function.body) {
                IntegerConstants visibleConstants = constants;
                for (const ParameterInfo& parameter : function.params) {
                    visibleConstants.erase(parameter.name);
                }
                std::set<std::string> localNames;
                collectDeclaredNames(*function.body, localNames);
                for (const std::string& name : localNames) {
                    visibleConstants.erase(name);
                }
                changed |= optimizeBlock(*function.body, visibleConstants);
            }
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(LocalArrayInitPass)

}  // namespace mc::mir_detail

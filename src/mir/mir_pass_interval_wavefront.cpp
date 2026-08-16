#include "mir_pass_interval_wavefront_internal.h"

namespace mc::mir_detail {
namespace {

using interval_wavefront::IntervalNest;

struct AffineForm {
    std::unordered_map<std::string, std::int64_t> coefficients;
    std::int64_t constant = 0;
};

bool checkedAdd(std::int64_t lhs, std::int64_t rhs, std::int64_t& result) {
    if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
        (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs)) {
        return false;
    }
    result = lhs + rhs;
    return true;
}

bool checkedMultiply(std::int64_t lhs, std::int64_t rhs,
                     std::int64_t& result) {
    const __int128 product = static_cast<__int128>(lhs) * rhs;
    if (product < std::numeric_limits<std::int64_t>::min() ||
        product > std::numeric_limits<std::int64_t>::max()) {
        return false;
    }
    result = static_cast<std::int64_t>(product);
    return true;
}

bool combineAffine(AffineForm& destination, const AffineForm& source,
                   std::int64_t scale) {
    std::int64_t scaledConstant = 0;
    if (!checkedMultiply(source.constant, scale, scaledConstant) ||
        !checkedAdd(destination.constant, scaledConstant,
                    destination.constant)) {
        return false;
    }
    for (const auto& [name, coefficient] : source.coefficients) {
        std::int64_t scaled = 0;
        std::int64_t combined = 0;
        if (!checkedMultiply(coefficient, scale, scaled) ||
            !checkedAdd(destination.coefficients[name], scaled, combined)) {
            return false;
        }
        if (combined == 0) {
            destination.coefficients.erase(name);
        } else {
            destination.coefficients[name] = combined;
        }
    }
    return true;
}

bool affineIndex(const MirExpr& expression,
                 const std::set<std::string>& variables, AffineForm& result) {
    if (const std::string* loaded = scalarLoadName(&expression)) {
        if (variables.count(*loaded) == 0) return false;
        result.coefficients[*loaded] = 1;
        return true;
    }
    if (isScalarConst(expression)) {
        return parseExactInt(expression.value, result.constant);
    }
    if (expression.kind == MirExprKind::Unary && expression.op == "-" &&
        expression.operands.size() == 1) {
        AffineForm operand;
        return affineIndex(*expression.operands[0], variables, operand) &&
               combineAffine(result, operand, -1);
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2) {
        return false;
    }
    if (expression.op == "+" || expression.op == "-") {
        AffineForm lhs;
        AffineForm rhs;
        return affineIndex(*expression.operands[0], variables, lhs) &&
               affineIndex(*expression.operands[1], variables, rhs) &&
               combineAffine(result, lhs, 1) &&
               combineAffine(result, rhs, expression.op == "+" ? 1 : -1);
    }
    if (expression.op != "*") return false;
    const MirExpr* constant = nullptr;
    const MirExpr* affine = nullptr;
    if (isScalarConst(*expression.operands[0])) {
        constant = expression.operands[0].get();
        affine = expression.operands[1].get();
    } else if (isScalarConst(*expression.operands[1])) {
        constant = expression.operands[1].get();
        affine = expression.operands[0].get();
    } else {
        return false;
    }
    std::int64_t scale = 0;
    AffineForm operand;
    return parseExactInt(constant->value, scale) &&
           affineIndex(*affine, variables, operand) &&
           combineAffine(result, operand, scale);
}

std::int64_t coefficient(const AffineForm& form, const std::string& name) {
    auto found = form.coefficients.find(name);
    return found == form.coefficients.end() ? 0 : found->second;
}

bool exactInduction(const AffineForm& form, const std::string& name) {
    return form.constant == 0 && form.coefficients.size() == 1 &&
           coefficient(form, name) == 1;
}

bool boundedAboveByZero(AffineForm expression, const IntervalNest& nest,
                        const std::set<std::string>& activeSplits,
                        bool strict) {
    std::string split;
    for (const std::string& candidate : nest.splitInductions) {
        if (coefficient(expression, candidate) == 0) continue;
        if (!split.empty() || activeSplits.count(candidate) == 0) return false;
        split = candidate;
    }
    std::int64_t rowCoefficient = coefficient(expression, nest.row) +
                                  coefficient(expression, nest.column);
    for (const std::string& candidate : nest.splitInductions) {
        rowCoefficient += coefficient(expression, candidate);
    }
    if (rowCoefficient != 0) return false;

    const std::int64_t distanceCoefficient =
        coefficient(expression, nest.column);
    std::int64_t maximum = 0;
    if (split.empty()) {
        if (distanceCoefficient > 0 ||
            !checkedAdd(distanceCoefficient, expression.constant, maximum)) {
            return false;
        }
    } else {
        const std::int64_t splitCoefficient = coefficient(expression, split);
        std::int64_t slope = 0;
        if (splitCoefficient >= 0) {
            if (!checkedAdd(distanceCoefficient, splitCoefficient, slope) ||
                slope > 0 || !checkedMultiply(slope, 2, maximum) ||
                !checkedAdd(maximum, expression.constant, maximum) ||
                !checkedAdd(maximum, -splitCoefficient, maximum)) {
                return false;
            }
        } else if (distanceCoefficient > 0 ||
                   !checkedMultiply(distanceCoefficient, 2, maximum) ||
                   !checkedAdd(maximum, splitCoefficient, maximum) ||
                   !checkedAdd(maximum, expression.constant, maximum)) {
            return false;
        }
    }
    return strict ? maximum < 0 : maximum <= 0;
}

bool containedStrictSubinterval(
    const MirAddress& address, const IntervalNest& nest,
    const std::set<std::string>& activeSplits) {
    if (address.indices.size() != 2) return false;
    std::set<std::string> variables = {nest.row, nest.column};
    variables.insert(nest.splitInductions.begin(),
                     nest.splitInductions.end());
    AffineForm loadedRow;
    AffineForm loadedColumn;
    if (!affineIndex(*address.indices[0], variables, loadedRow) ||
        !affineIndex(*address.indices[1], variables, loadedColumn)) {
        return false;
    }

    // A contained subinterval cannot cross into a different tile on the same
    // tile-distance frontier. If neither endpoint crosses a tile boundary, the
    // source row-descending/column-ascending order handles the dependence.
    AffineForm rowContainment;
    rowContainment.coefficients[nest.row] = 1;
    AffineForm columnContainment = loadedColumn;
    columnContainment.coefficients[nest.column] -= 1;
    AffineForm rankDifference = loadedColumn;
    if (!combineAffine(rowContainment, loadedRow, -1) ||
        !boundedAboveByZero(rowContainment, nest, activeSplits, false) ||
        !boundedAboveByZero(columnContainment, nest, activeSplits, false) ||
        !combineAffine(rankDifference, loadedRow, -1)) {
        return false;
    }
    rankDifference.coefficients[nest.column] -= 1;
    rankDifference.coefficients[nest.row] += 1;
    return boundedAboveByZero(rankDifference, nest, activeSplits, true);
}

bool scalarDefinition(const MirStmt& statement, std::string& name,
                      const MirExpr*& value) {
    if (statement.kind == MirStmtKind::Store && statement.address &&
        statement.address->indices.empty() && statement.expr) {
        name = statement.address->name;
        value = statement.expr.get();
        return true;
    }
    if (statement.kind == MirStmtKind::Local && statement.local.type.isScalar() &&
        statement.local.init && statement.local.init->kind == MirInitKind::Expr &&
        statement.local.init->expr) {
        name = statement.local.name;
        value = statement.local.init->expr.get();
        return true;
    }
    return false;
}

bool definitionIsOffset(const MirStmt& statement, const std::string& output,
                        const std::string& input, const std::string& op,
                        std::int64_t offset) {
    std::string name;
    const MirExpr* value = nullptr;
    return scalarDefinition(statement, name, value) && name == output && value &&
           value->kind == MirExprKind::Binary && value->op == op &&
           value->operands.size() == 2 &&
           isLoadOf(value->operands[0].get(), input) &&
           isIntegerConstant(value->operands[1].get(), offset);
}

bool unitLatch(const MirStmt& statement, const std::string& induction,
               const std::string& op) {
    return definitionIsOffset(statement, induction, induction, op, 1);
}

bool canonicalLoop(const MirStmt& loop, const std::string& induction,
                   const std::string& op, const MirExpr& bound,
                   const std::string& step) {
    return loop.kind == MirStmtKind::While && loop.body && loop.condition &&
           loop.condition->kind == MirExprKind::Binary &&
           loop.condition->op == op && loop.condition->operands.size() == 2 &&
           isLoadOf(loop.condition->operands[0].get(), induction) &&
           sameVectorExpr(*loop.condition->operands[1], bound) &&
           loop.metadata.count("canonical") != 0 &&
           loop.metadata.at("canonical") == "true" &&
           loop.metadata.count("induction") != 0 &&
           loop.metadata.at("induction") == induction &&
           loop.metadata.count("step") != 0 &&
           loop.metadata.at("step") == step;
}

bool findSplitLoops(IntervalNest& nest) {
    if (!nest.inner->body || nest.inner->body->kind != MirStmtKind::Block) {
        return false;
    }
    std::size_t allNestedLoops = 0;
    std::function<void(const MirStmt&)> countLoops = [&](const MirStmt& statement) {
        if (statement.kind == MirStmtKind::While) ++allNestedLoops;
        if (statement.thenStmt) countLoops(*statement.thenStmt);
        if (statement.elseStmt) countLoops(*statement.elseStmt);
        if (statement.body) countLoops(*statement.body);
        for (const MirStmtPtr& child : statement.statements) countLoops(*child);
    };
    for (const MirStmtPtr& statement : nest.inner->body->statements) {
        countLoops(*statement);
    }

    std::size_t directLoops = 0;
    for (std::size_t index = 0; index < nest.inner->body->statements.size(); ++index) {
        MirStmt& loop = *nest.inner->body->statements[index];
        if (loop.kind != MirStmtKind::While) continue;
        ++directLoops;
        auto induction = loop.metadata.find("induction");
        if (induction == loop.metadata.end() || induction->second.empty() ||
            !canonicalLoop(loop, induction->second, "<",
                           *makeScalarLoad(loop.loc, nest.column,
                                           Type::intType()),
                           "1")) {
            return false;
        }
        std::size_t previous = index;
        while (previous > 0 &&
               nest.inner->body->statements[previous - 1]->kind ==
                   MirStmtKind::Nop) {
            --previous;
        }
        MirStmt* latch = lastStmtInBody(loop.body.get());
        if (previous == 0 || !latch ||
            !definitionIsOffset(*nest.inner->body->statements[previous - 1],
                                induction->second, nest.row, "+", 1) ||
            !unitLatch(*latch, induction->second, "+")) {
            return false;
        }
        nest.splitInductions.push_back(induction->second);
        nest.controlStores.insert(
            nest.inner->body->statements[previous - 1].get());
        nest.controlStores.insert(latch);
        if (nest.inner->body->statements[previous - 1]->kind ==
            MirStmtKind::Store) {
            nest.externallyDeclaredSplits.insert(induction->second);
        }
    }
    return directLoops == allNestedLoops;
}

void collectIndexedStores(const MirStmt& statement,
                          std::vector<const MirAddress*>& stores) {
    if (statement.kind == MirStmtKind::Store && statement.address &&
        !statement.address->indices.empty()) {
        stores.push_back(statement.address.get());
    }
    if (statement.thenStmt) collectIndexedStores(*statement.thenStmt, stores);
    if (statement.elseStmt) collectIndexedStores(*statement.elseStmt, stores);
    if (statement.body) collectIndexedStores(*statement.body, stores);
    for (const MirStmtPtr& child : statement.statements) {
        collectIndexedStores(*child, stores);
    }
}

bool validateExpression(const MirExpr* expression, const IntervalNest& nest,
                        const std::set<std::string>& activeSplits,
                        std::set<std::string>& readArrays,
                        std::size_t& strictReads) {
    if (!expression || expression->kind == MirExprKind::Const ||
        expression->kind == MirExprKind::String) {
        return true;
    }
    if (expression->kind == MirExprKind::Call) return false;
    if ((expression->kind == MirExprKind::Load ||
         expression->kind == MirExprKind::Address) &&
        expression->address && !expression->address->indices.empty()) {
        if (expression->kind != MirExprKind::Load) return false;
        if (expression->address->name == nest.target) {
            std::set<std::string> variables = {nest.row, nest.column};
            variables.insert(nest.splitInductions.begin(),
                             nest.splitInductions.end());
            AffineForm first;
            AffineForm second;
            if (expression->address->indices.size() != 2 ||
                !affineIndex(*expression->address->indices[0], variables,
                             first) ||
                !affineIndex(*expression->address->indices[1], variables,
                             second)) {
                return false;
            }
            const bool current = exactInduction(first, nest.row) &&
                                 exactInduction(second, nest.column);
            if (!current) {
                if (!containedStrictSubinterval(*expression->address, nest,
                                                activeSplits)) {
                    return false;
                }
                ++strictReads;
            }
        } else {
            readArrays.insert(expression->address->name);
        }
    }
    if (expression->address) {
        if (addressHasSideEffects(*expression->address)) return false;
        for (const MirExprPtr& index : expression->address->indices) {
            if (!validateExpression(index.get(), nest, activeSplits,
                                    readArrays, strictReads)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (!validateExpression(operand.get(), nest, activeSplits, readArrays,
                                strictReads)) {
            return false;
        }
    }
    return true;
}

bool validateCell(const MirStmt& statement, const IntervalNest& nest,
                  const std::set<std::string>& localScalars,
                  std::set<std::string> activeSplits,
                  std::set<std::string>& readArrays,
                  std::size_t& strictReads) {
    if (statement.kind == MirStmtKind::Break ||
        statement.kind == MirStmtKind::Continue ||
        statement.kind == MirStmtKind::Return ||
        statement.kind == MirStmtKind::ParallelFor ||
        statement.kind == MirStmtKind::VectorMulAdd ||
        statement.kind == MirStmtKind::VectorFill ||
        statement.kind == MirStmtKind::VectorAxpy ||
        statement.kind == MirStmtKind::VectorDivAdd) {
        return false;
    }
    if (statement.kind == MirStmtKind::While) {
        auto induction = statement.metadata.find("induction");
        if (induction == statement.metadata.end() ||
            std::find(nest.splitInductions.begin(),
                      nest.splitInductions.end(), induction->second) ==
                nest.splitInductions.end()) {
            return false;
        }
        activeSplits.insert(induction->second);
    }
    if (statement.kind == MirStmtKind::Store && statement.address) {
        if (statement.address->indices.empty()) {
            const std::string& name = statement.address->name;
            const bool controlName =
                name == nest.row || name == nest.column ||
                std::find(nest.splitInductions.begin(),
                          nest.splitInductions.end(), name) !=
                    nest.splitInductions.end();
            if ((controlName && nest.controlStores.count(&statement) == 0) ||
                (!controlName && localScalars.count(name) == 0)) {
                return false;
            }
        } else {
            if (statement.address->name != nest.target ||
                statement.address->indices.size() != 2) {
                return false;
            }
            std::set<std::string> variables = {nest.row, nest.column};
            variables.insert(nest.splitInductions.begin(),
                             nest.splitInductions.end());
            AffineForm first;
            AffineForm second;
            if (!affineIndex(*statement.address->indices[0], variables, first) ||
                !affineIndex(*statement.address->indices[1], variables,
                             second) ||
                !exactInduction(first, nest.row) ||
                !exactInduction(second, nest.column)) {
                return false;
            }
        }
        if (addressHasSideEffects(*statement.address)) return false;
        for (const MirExprPtr& index : statement.address->indices) {
            if (!validateExpression(index.get(), nest, activeSplits,
                                    readArrays, strictReads)) {
                return false;
            }
        }
    }
    auto validateInitializer = [&](const MirInit* initializer,
                                   auto&& self) -> bool {
        if (!initializer) return true;
        if (!validateExpression(initializer->expr.get(), nest, activeSplits,
                                readArrays, strictReads)) {
            return false;
        }
        for (const MirInitPtr& child : initializer->children) {
            if (!self(child.get(), self)) return false;
        }
        return true;
    };
    if (!validateInitializer(statement.local.init.get(),
                             validateInitializer)) {
        return false;
    }
    for (const MirExpr* expression :
         {statement.expr.get(), statement.secondaryExpr.get(),
          statement.condition.get()}) {
        if (!validateExpression(expression, nest, activeSplits, readArrays,
                                strictReads)) {
            return false;
        }
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (!validateExpression(operand.get(), nest, activeSplits, readArrays,
                                strictReads)) {
            return false;
        }
    }
    if (statement.thenStmt &&
        !validateCell(*statement.thenStmt, nest, localScalars, activeSplits,
                      readArrays, strictReads)) {
        return false;
    }
    if (statement.elseStmt &&
        !validateCell(*statement.elseStmt, nest, localScalars, activeSplits,
                      readArrays, strictReads)) {
        return false;
    }
    if (statement.body &&
        !validateCell(*statement.body, nest, localScalars, activeSplits,
                      readArrays, strictReads)) {
        return false;
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (!validateCell(*child, nest, localScalars, activeSplits, readArrays,
                          strictReads)) {
            return false;
        }
    }
    return true;
}

bool proveIntervalNestImpl(
    MirStmt& initialization, MirStmt& outer, const MirFunction& function,
    const std::set<std::string>& globals,
    const std::set<std::string>& distinctPairs, IntervalNest& nest) {
    if (outer.kind != MirStmtKind::While || !outer.body ||
        outer.body->kind != MirStmtKind::Block || !outer.condition ||
        outer.condition->kind != MirExprKind::Binary ||
        outer.condition->op != ">=" ||
        outer.condition->operands.size() != 2) {
        return false;
    }
    auto induction = outer.metadata.find("induction");
    if (induction == outer.metadata.end() || induction->second.empty() ||
        outer.metadata["canonical"] != "true" ||
        outer.metadata["step"] != "-1" ||
        !isLoadOf(outer.condition->operands[0].get(), induction->second) ||
        !isScalarConst(*outer.condition->operands[1]) ||
        !parseExactInt(outer.condition->operands[1]->value, nest.lower) ||
        nest.lower == std::numeric_limits<std::int32_t>::min()) {
        return false;
    }
    nest.outer = &outer;
    nest.row = induction->second;
    std::string initialized;
    const MirExpr* initialValue = nullptr;
    if (!scalarDefinition(initialization, initialized, initialValue) ||
        initialized != nest.row || !initialValue ||
        exprHasSideEffects(*initialValue)) {
        return false;
    }

    std::size_t columnInitPosition = outer.body->statements.size();
    std::size_t innerPosition = outer.body->statements.size();
    std::size_t outerLatchPosition = outer.body->statements.size();
    for (std::size_t index = 0; index < outer.body->statements.size(); ++index) {
        MirStmt& statement = *outer.body->statements[index];
        if (statement.kind == MirStmtKind::Nop) continue;
        std::string name;
        const MirExpr* value = nullptr;
        if (scalarDefinition(statement, name, value) && value &&
            definitionIsOffset(statement, name, nest.row, "+", 1)) {
            if (!nest.column.empty()) return false;
            nest.column = name;
            nest.columnDeclaredOutside =
                statement.kind == MirStmtKind::Store;
            nest.innerInitialization = &statement;
            columnInitPosition = index;
            continue;
        }
        if (statement.kind == MirStmtKind::While) {
            if (nest.inner) return false;
            nest.inner = &statement;
            innerPosition = index;
            continue;
        }
        if (unitLatch(statement, nest.row, "-")) {
            if (nest.outerLatch) return false;
            nest.outerLatch = &statement;
            outerLatchPosition = index;
            continue;
        }
        return false;
    }
    if (nest.column.empty() || !nest.inner || !nest.outerLatch ||
        !(columnInitPosition < innerPosition &&
          innerPosition < outerLatchPosition) ||
        !nest.inner->condition ||
        nest.inner->condition->kind != MirExprKind::Binary ||
        nest.inner->condition->op != "<" ||
        nest.inner->condition->operands.size() != 2 ||
        !isLoadOf(nest.inner->condition->operands[0].get(), nest.column) ||
        !nest.inner->body || nest.inner->body->kind != MirStmtKind::Block) {
        return false;
    }
    nest.upper = nest.inner->condition->operands[1].get();
    if (!canonicalLoop(*nest.inner, nest.column, "<", *nest.upper, "1") ||
        exprHasSideEffects(*nest.upper) || exprReadsName(nest.upper, nest.row) ||
        exprReadsName(nest.upper, nest.column)) {
        return false;
    }
    std::set<std::string> upperReads;
    std::set<std::string> loopReads;
    std::set<std::string> loopWrites;
    collectExprReads(*nest.upper, upperReads);
    collectStmtReadsWrites(outer, loopReads, loopWrites);
    for (const std::string& read : upperReads) {
        if (loopWrites.count(read) != 0) return false;
    }
    MirExprPtr expectedInitial = makeBinaryExpr(
        initialization.loc, "-", cloneMirExpr(*nest.upper),
        makeIntConst(initialization.loc, 1));
    foldExpr(expectedInitial);
    MirExprPtr actualInitial = cloneMirExpr(*initialValue);
    foldExpr(actualInitial);
    if (!sameVectorExpr(*actualInitial, *expectedInitial)) return false;
    for (const MirStmtPtr& statement : nest.inner->body->statements) {
        if (statement->kind == MirStmtKind::Nop) continue;
        if (unitLatch(*statement, nest.column, "+")) {
            if (nest.innerLatch) return false;
            nest.innerLatch = statement.get();
        }
    }
    if (!nest.innerLatch ||
        lastStmtInBody(nest.inner->body.get()) != nest.innerLatch ||
        !findSplitLoops(nest)) {
        return false;
    }
    nest.controlStores.insert(nest.innerLatch);

    std::vector<const MirAddress*> stores;
    collectIndexedStores(*nest.inner->body, stores);
    if (stores.empty()) return false;
    nest.target = stores.front()->name;
    if (nest.target.empty()) return false;

    std::set<std::string> localScalars;
    std::function<void(const MirStmt&)> collectLocalScalars =
        [&](const MirStmt& statement) {
            if (statement.kind == MirStmtKind::Local &&
                statement.local.type.isScalar()) {
                localScalars.insert(statement.local.name);
            }
            if (statement.thenStmt) collectLocalScalars(*statement.thenStmt);
            if (statement.elseStmt) collectLocalScalars(*statement.elseStmt);
            if (statement.body) collectLocalScalars(*statement.body);
            for (const MirStmtPtr& child : statement.statements) {
                collectLocalScalars(*child);
            }
        };
    collectLocalScalars(*nest.inner->body);
    std::set<std::string> readArrays;
    std::size_t strictReads = 0;
    if (!validateCell(*nest.inner->body, nest, localScalars, {}, readArrays,
                      strictReads) ||
        strictReads == 0) {
        return false;
    }

    std::set<std::string> parameterArrays;
    for (const ParameterInfo& parameter : function.params) {
        if (parameter.type.isArray()) parameterArrays.insert(parameter.name);
    }
    std::set<std::string> localArrays;
    collectLocalArrayObjects(*function.body, localArrays);
    for (const std::string& read : readArrays) {
        if (read == nest.target) continue;
        const bool targetMayAlias = parameterArrays.count(nest.target) != 0;
        const bool readMayAlias = parameterArrays.count(read) != 0;
        const bool bothFixedObjects =
            !targetMayAlias && !readMayAlias &&
            (globals.count(nest.target) != 0 ||
             localArrays.count(nest.target) != 0) &&
            (globals.count(read) != 0 || localArrays.count(read) != 0);
        if (!bothFixedObjects &&
            distinctPairs.count(parallelAliasPair(nest.target, read)) == 0) {
            return false;
        }
    }
    return true;
}

}  // namespace

namespace interval_wavefront {

bool proveIntervalNest(MirStmt& initialization, MirStmt& outer,
                       const MirFunction& function,
                       const std::set<std::string>& globals,
                       const std::set<std::string>& distinctPairs,
                       IntervalNest& nest) {
    return proveIntervalNestImpl(initialization, outer, function, globals,
                                 distinctPairs, nest);
}

}  // namespace interval_wavefront
}  // namespace mc::mir_detail

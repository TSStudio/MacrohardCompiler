#include "mir_pass_support.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>

namespace mc::mir_detail {
namespace {

struct FixedLoop {
    std::string induction;
    std::int64_t lower = 0;
    std::int64_t upper = 0;
    std::int64_t step = 0;
    std::size_t tripCount = 0;
};

struct TableData {
    MirStmt* declaration = nullptr;
    std::vector<MirExprPtr> values;
    std::vector<bool> written;
};

struct IntervalLeaf {
    MirStmt* block = nullptr;
    std::int64_t lower = 0;
    std::int64_t upper = 0;
};

bool parseFixedLoop(const MirStmt& loop, FixedLoop& result) {
    if (loop.kind != MirStmtKind::While || !loop.body ||
        loop.metadata.find("canonical") == loop.metadata.end() ||
        loop.metadata.at("canonical") != "true" ||
        loop.metadata.find("induction") == loop.metadata.end() ||
        loop.metadata.find("lower") == loop.metadata.end() ||
        loop.metadata.find("upper") == loop.metadata.end() ||
        loop.metadata.find("step") == loop.metadata.end() ||
        loop.metadata.find("bound_op") == loop.metadata.end()) {
        return false;
    }
    if (loop.metadata.at("bound_op") != "<") return false;
    if (!parseExactInt(loop.metadata.at("lower"), result.lower) ||
        !parseExactInt(loop.metadata.at("upper"), result.upper) ||
        !parseExactInt(loop.metadata.at("step"), result.step) ||
        result.step != 1 || result.lower < 0 || result.upper <= result.lower) {
        return false;
    }
    const std::int64_t trip = result.upper - result.lower;
    if (trip <= 0 || trip > 128) return false;
    result.induction = loop.metadata.at("induction");
    result.tripCount = static_cast<std::size_t>(trip);
    return true;
}

void substituteInduction(MirExprPtr& expression, const std::string& induction,
                         std::int64_t value) {
    if (!expression) return;
    if (expression->kind == MirExprKind::Load && expression->address &&
        expression->address->indices.empty() &&
        expression->address->name == induction) {
        expression = makeIntConst(expression->loc, value);
        return;
    }
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            substituteInduction(index, induction, value);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        substituteInduction(operand, induction, value);
    }
}

MirExprPtr materializeConstant(MirExprPtr expression,
                               const std::string& induction,
                               std::int64_t value) {
    substituteInduction(expression, induction, value);
    foldExpr(expression);
    if (!expression || !isScalarConst(*expression) ||
        exprHasSideEffects(*expression)) {
        return nullptr;
    }
    return expression;
}

bool collectTableStores(
    const MirStmt& statement, const FixedLoop& loop, std::int64_t value,
    const std::set<std::string>& arrayNames,
    std::map<std::string, TableData>& tables, std::size_t& inductionStores) {
    if (statement.kind == MirStmtKind::Nop) return true;
    if (statement.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : statement.statements) {
            if (!collectTableStores(*child, loop, value, arrayNames, tables,
                                    inductionStores)) {
                return false;
            }
        }
        return true;
    }
    if (statement.kind == MirStmtKind::If && statement.condition) {
        MirExprPtr condition = cloneMirExpr(*statement.condition);
        condition = materializeConstant(std::move(condition), loop.induction, value);
        bool branch = false;
        if (!condition || !constBool(*condition, branch)) return false;
        const MirStmt* selected = branch ? statement.thenStmt.get()
                                         : statement.elseStmt.get();
        if (!selected) return true;
        return collectTableStores(*selected, loop, value, arrayNames, tables,
                                  inductionStores);
    }
    if (statement.kind != MirStmtKind::Store || !statement.address ||
        !statement.expr) {
        return false;
    }

    MirExprPtr index;
    if (!statement.address->indices.empty()) {
        if (statement.address->indices.size() != 1) return false;
        index = materializeConstant(cloneMirExpr(*statement.address->indices[0]),
                                    loop.induction, value);
        if (!index || intValue(*index) != value) return false;
    }
    MirExprPtr stored = materializeConstant(cloneMirExpr(*statement.expr),
                                            loop.induction, value);
    if (!stored) return false;

    if (statement.address->indices.empty() &&
        statement.address->name == loop.induction) {
        if (inductionStores++ != 0 || intValue(*stored) != value + loop.step) {
            return false;
        }
        return true;
    }
    if (statement.address->indices.empty() ||
        arrayNames.find(statement.address->name) == arrayNames.end()) {
        return false;
    }
    TableData& table = tables[statement.address->name];
    if (value < 0 || static_cast<std::size_t>(value) >= table.values.size() ||
        table.written[static_cast<std::size_t>(value)]) {
        return false;
    }
    table.values[static_cast<std::size_t>(value)] = std::move(stored);
    table.written[static_cast<std::size_t>(value)] = true;
    return true;
}

bool statementMentions(const MirStmt& statement, const std::string& name) {
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(statement, reads, writes);
    return reads.count(name) != 0 || writes.count(name) != 0;
}

MirInitPtr makeConstantList(const MirStmt& declaration,
                            std::vector<MirExprPtr> values) {
    auto init = std::make_unique<MirInit>();
    init->kind = MirInitKind::List;
    init->loc = declaration.loc;
    for (MirExprPtr& value : values) {
        auto element = std::make_unique<MirInit>();
        element->kind = MirInitKind::Expr;
        element->loc = value->loc;
        element->expr = std::move(value);
        init->children.push_back(std::move(element));
    }
    return init;
}

bool materializeLoop(MirStmt& block, std::size_t loopIndex,
                     MirStmt& loop,
                     const std::unordered_map<std::string, bool>& pureFunctions) {
    FixedLoop fixed;
    if (!parseFixedLoop(loop, fixed) || stmtHasCall(loop) ||
        stmtHasBreakOrContinue(loop) || !loop.body ||
        loop.body->kind != MirStmtKind::Block) {
        return false;
    }

    std::set<std::string> arrayNames;
    std::map<std::string, MirStmt*> declarations;
    std::size_t inductionDeclaration = block.statements.size();
    for (std::size_t i = 0; i < loopIndex; ++i) {
        MirStmt& statement = *block.statements[i];
        if (statement.kind != MirStmtKind::Local) continue;
        if (statement.local.name == fixed.induction &&
            statement.local.type.isScalar()) {
            inductionDeclaration = i;
        }
        if (statement.local.type.dims.size() == 1 &&
            statement.local.type.dims.front() ==
                static_cast<std::int64_t>(fixed.tripCount) &&
            !statement.local.init) {
            arrayNames.insert(statement.local.name);
            declarations.emplace(statement.local.name, &statement);
        }
    }
    if (arrayNames.empty() || inductionDeclaration == block.statements.size()) {
        return false;
    }

    std::size_t firstDeclaration = inductionDeclaration;
    for (std::size_t index = 0; index < loopIndex; ++index) {
        const MirStmt& statement = *block.statements[index];
        if (statement.kind == MirStmtKind::Local &&
            declarations.count(statement.local.name) != 0) {
            firstDeclaration = std::min(firstDeclaration, index);
        }
    }
    bool initializeAtLoop = false;
    for (std::size_t index = firstDeclaration + 1; index < loopIndex;
         ++index) {
        const MirStmt& statement = *block.statements[index];
        if (stmtHasCall(statement) &&
            !stmtCallsOnlyPureScalarFunctions(statement, pureFunctions)) {
            initializeAtLoop = true;
            break;
        }
    }

    for (const auto& declaration : declarations) {
        for (std::size_t i = 0; i < loopIndex; ++i) {
            if (block.statements[i].get() == declaration.second) continue;
            if (statementMentions(*block.statements[i], declaration.first)) {
                return false;
            }
        }
    }

    std::map<std::string, TableData> tables;
    for (const auto& declaration : declarations) {
        TableData table;
        table.declaration = declaration.second;
        table.values.resize(fixed.tripCount);
        table.written.assign(fixed.tripCount, false);
        tables.emplace(declaration.first, std::move(table));
    }
    std::size_t totalInductionStores = 0;
    for (std::size_t iteration = 0; iteration < fixed.tripCount; ++iteration) {
        const std::int64_t value = fixed.lower + static_cast<std::int64_t>(iteration);
        std::size_t iterationInductionStores = 0;
        if (!collectTableStores(*loop.body, fixed, value, arrayNames, tables,
                                iterationInductionStores)) {
            return false;
        }
        if (iterationInductionStores != 1) return false;
        totalInductionStores += iterationInductionStores;
    }
    if (totalInductionStores != fixed.tripCount) return false;
    for (const auto& table : tables) {
        if (!std::all_of(table.second.written.begin(), table.second.written.end(),
                         [](bool written) { return written; })) {
            return false;
        }
    }

    std::vector<MirStmtPtr> replacement;
    for (auto& table : tables) {
        MirStmt* declaration = table.second.declaration;
        if (!initializeAtLoop) {
            declaration->local.init =
                makeConstantList(*declaration, std::move(table.second.values));
            declaration->local.metadata["constant_table_init"] =
                "fixed-induction-sweep-v1";
            declaration->local.metadata["fully_initialized"] = "true";
            continue;
        }
        for (std::size_t index = 0; index < table.second.values.size();
             ++index) {
            auto store = std::make_unique<MirStmt>();
            store->kind = MirStmtKind::Store;
            store->loc = loop.loc;
            store->address = std::make_unique<MirAddress>();
            store->address->loc = loop.loc;
            store->address->name = declaration->local.name;
            store->address->type = declaration->local.type;
            store->address->indices.push_back(
                makeIntConst(loop.loc, static_cast<std::int64_t>(index)));
            store->expr = std::move(table.second.values[index]);
            store->metadata["constant_table_init"] =
                "fixed-induction-sweep-at-original-site-v1";
            replacement.push_back(std::move(store));
        }
        declaration->local.metadata["constant_table_init"] =
            "materialized-at-original-site-v1";
    }
    const std::int64_t finalValue = fixed.upper;
    replacement.push_back(makeScalarStore(loop.loc, fixed.induction,
                                          Type::intType(),
                                          makeIntConst(loop.loc, finalValue)));

    block.statements.erase(block.statements.begin() +
                           static_cast<std::ptrdiff_t>(loopIndex));
    block.statements.insert(block.statements.begin() +
                                static_cast<std::ptrdiff_t>(loopIndex),
                            std::make_move_iterator(replacement.begin()),
                            std::make_move_iterator(replacement.end()));
    return true;
}

bool materializeInStmt(
    MirStmt& statement,
    const std::unordered_map<std::string, bool>& pureFunctions);

bool materializeInBlock(
    MirStmt& block,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    bool changed = false;
    for (auto& statement : block.statements) {
        changed |= materializeInStmt(*statement, pureFunctions);
    }
    for (std::size_t i = 0; i < block.statements.size(); ++i) {
        if (block.statements[i]->kind == MirStmtKind::While &&
            materializeLoop(block, i, *block.statements[i], pureFunctions)) {
            changed = true;
            ++i;
        }
    }
    return changed;
}

bool materializeInStmt(
    MirStmt& statement,
    const std::unordered_map<std::string, bool>& pureFunctions) {
    bool changed = false;
    if (statement.thenStmt) {
        changed |= materializeInStmt(*statement.thenStmt, pureFunctions);
    }
    if (statement.elseStmt) {
        changed |= materializeInStmt(*statement.elseStmt, pureFunctions);
    }
    if (statement.body) {
        changed |= materializeInStmt(*statement.body, pureFunctions);
    }
    if (statement.kind == MirStmtKind::Block) {
        changed |= materializeInBlock(statement, pureFunctions);
    }
    return changed;
}

bool canPromoteExpression(const MirExpr& expression,
                          const std::string& name) {
    if (expression.address) {
        if (expression.address->name == name && expression.kind != MirExprKind::Load) {
            return false;
        }
        for (const MirExprPtr& index : expression.address->indices) {
            if (!canPromoteExpression(*index, name)) return false;
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        if (!canPromoteExpression(*operand, name)) return false;
    }
    return true;
}

bool canPromoteInitializer(const MirInit& initializer,
                           const std::string& name) {
    if (initializer.expr &&
        !canPromoteExpression(*initializer.expr, name)) {
        return false;
    }
    return std::all_of(
        initializer.children.begin(), initializer.children.end(),
        [&](const MirInitPtr& child) {
            return child && canPromoteInitializer(*child, name);
        });
}

bool canPromoteStatement(const MirStmt& statement, const MirStmt* declaration,
                         const std::string& name) {
    if (statement.kind == MirStmtKind::Local && &statement != declaration &&
        statement.local.name == name) {
        return false;
    }
    if (statement.kind == MirStmtKind::Store && statement.address &&
        statement.address->name == name) {
        return false;
    }
    for (const MirAddress* address : {statement.address.get(),
                                      statement.sourceAddress.get(),
                                      statement.coefficientAddress.get()}) {
        if (address && address->name == name) return false;
        if (address) {
            for (const MirExprPtr& index : address->indices) {
                if (!canPromoteExpression(*index, name)) return false;
            }
        }
    }
    if (statement.expr && !canPromoteExpression(*statement.expr, name)) {
        return false;
    }
    if (statement.secondaryExpr &&
        !canPromoteExpression(*statement.secondaryExpr, name)) {
        return false;
    }
    if (statement.condition &&
        !canPromoteExpression(*statement.condition, name)) {
        return false;
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (!canPromoteExpression(*operand, name)) return false;
    }
    if (statement.local.init &&
        !canPromoteInitializer(*statement.local.init, name)) {
        return false;
    }
    for (const ParameterInfo& capture : statement.captures) {
        if (capture.name == name) return false;
    }
    if (statement.thenStmt &&
        !canPromoteStatement(*statement.thenStmt, declaration, name)) {
        return false;
    }
    if (statement.elseStmt &&
        !canPromoteStatement(*statement.elseStmt, declaration, name)) {
        return false;
    }
    if (statement.body &&
        !canPromoteStatement(*statement.body, declaration, name)) {
        return false;
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (!canPromoteStatement(*child, declaration, name)) return false;
    }
    return true;
}

void renameAddress(MirAddress& address, const std::string& from,
                   const std::string& to);

void renameInitializer(MirInit& initializer, const std::string& from,
                       const std::string& to);

void renameExpression(MirExpr& expression, const std::string& from,
                      const std::string& to) {
    if (expression.address) renameAddress(*expression.address, from, to);
    for (MirExprPtr& operand : expression.operands) {
        renameExpression(*operand, from, to);
    }
}

void renameAddress(MirAddress& address, const std::string& from,
                   const std::string& to) {
    if (address.name == from) address.name = to;
    for (MirExprPtr& index : address.indices) {
        renameExpression(*index, from, to);
    }
}

void renameInitializer(MirInit& initializer, const std::string& from,
                       const std::string& to) {
    if (initializer.expr) renameExpression(*initializer.expr, from, to);
    for (MirInitPtr& child : initializer.children) {
        renameInitializer(*child, from, to);
    }
}

void renameStatement(MirStmt& statement, const std::string& from,
                     const std::string& to) {
    for (MirAddress* address : {statement.address.get(),
                                statement.sourceAddress.get(),
                                statement.coefficientAddress.get()}) {
        if (address) renameAddress(*address, from, to);
    }
    if (statement.expr) renameExpression(*statement.expr, from, to);
    if (statement.secondaryExpr) {
        renameExpression(*statement.secondaryExpr, from, to);
    }
    if (statement.condition) renameExpression(*statement.condition, from, to);
    if (statement.local.init) {
        renameInitializer(*statement.local.init, from, to);
    }
    if (statement.thenStmt) renameStatement(*statement.thenStmt, from, to);
    if (statement.elseStmt) renameStatement(*statement.elseStmt, from, to);
    if (statement.body) renameStatement(*statement.body, from, to);
    for (MirStmtPtr& child : statement.statements) {
        renameStatement(*child, from, to);
    }
}

std::string freshTableGlobal(const MirModule& module) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& function : module.functions) {
        names.insert(function.name);
        for (const ParameterInfo& parameter : function.params) {
            names.insert(parameter.name);
        }
        if (function.body) collectFunctionLocalNames(*function.body, names);
    }
    for (std::size_t suffix = 0;; ++suffix) {
        const std::string name = "__mc_constant_table_" + std::to_string(suffix);
        if (!names.count(name)) return name;
    }
}

bool promoteConstantTable(MirModule& module, MirFunction& function,
                          MirStmt& block, std::size_t index) {
    MirStmt& declaration = *block.statements[index];
    if (declaration.kind != MirStmtKind::Local ||
        declaration.local.metadata.find("fully_initialized") ==
            declaration.local.metadata.end() ||
        !declaration.local.type.isArray() || !declaration.local.init ||
        declaration.local.init->kind != MirInitKind::List ||
        declaration.local.init->children.size() !=
            static_cast<std::size_t>(declaration.local.type.dims.front()) ||
        !canPromoteStatement(*function.body, &declaration,
                             declaration.local.name)) {
        return false;
    }

    MirDecl global;
    global.loc = declaration.local.loc;
    global.name = freshTableGlobal(module);
    global.type = declaration.local.type;
    global.isConst = true;
    global.init = std::move(declaration.local.init);
    global.metadata["constant_table_init"] = "fixed-induction-sweep-v1";
    const std::string oldName = declaration.local.name;
    module.globals.push_back(std::move(global));
    renameStatement(*function.body, oldName, module.globals.back().name);
    block.statements.erase(block.statements.begin() +
                           static_cast<std::ptrdiff_t>(index));
    return true;
}

bool promoteInStmt(MirModule& module, MirFunction& function, MirStmt& statement);

bool promoteInBlock(MirModule& module, MirFunction& function, MirStmt& block) {
    bool changed = false;
    for (std::size_t i = 0; i < block.statements.size();) {
        if (promoteConstantTable(module, function, block, i)) {
            changed = true;
            continue;
        }
        changed |= promoteInStmt(module, function, *block.statements[i]);
        ++i;
    }
    return changed;
}

bool promoteInStmt(MirModule& module, MirFunction& function,
                   MirStmt& statement) {
    bool changed = false;
    if (statement.thenStmt) changed |= promoteInStmt(module, function, *statement.thenStmt);
    if (statement.elseStmt) changed |= promoteInStmt(module, function, *statement.elseStmt);
    if (statement.body) changed |= promoteInStmt(module, function, *statement.body);
    if (statement.kind == MirStmtKind::Block) {
        changed |= promoteInBlock(module, function, statement);
    }
    return changed;
}

bool matchInductionLoad(const MirExpr& expression,
                        const std::string& induction) {
    return expression.kind == MirExprKind::Load && expression.address &&
           expression.address->indices.empty() &&
           expression.address->name == induction;
}

bool matchInductionBound(const MirExpr& condition,
                         const std::string& induction,
                         std::int64_t& bound) {
    if (condition.kind != MirExprKind::Binary || condition.op != "<" ||
        condition.operands.size() != 2 ||
        !matchInductionLoad(*condition.operands[0], induction) ||
        !isScalarConst(*condition.operands[1])) {
        return false;
    }
    bound = intValue(*condition.operands[1]);
    return true;
}

bool collectIntervalLeaves(MirStmt& statement, const std::string& induction,
                           std::int64_t lower, std::int64_t upper,
                           std::vector<IntervalLeaf>& leaves) {
    if (statement.kind == MirStmtKind::If && statement.condition &&
        statement.thenStmt && statement.elseStmt) {
        std::int64_t bound = 0;
        if (!matchInductionBound(*statement.condition, induction, bound) ||
            bound <= lower || bound >= upper) {
            return false;
        }
        return collectIntervalLeaves(*statement.thenStmt, induction, lower,
                                     bound, leaves) &&
               collectIntervalLeaves(*statement.elseStmt, induction, bound,
                                     upper, leaves);
    }
    if (statement.kind != MirStmtKind::Block || stmtHasCall(statement) ||
        stmtHasBreakOrContinue(statement) || stmtTerminates(statement)) {
        return false;
    }
    leaves.push_back({&statement, lower, upper});
    return true;
}

bool readConstantTable(const MirDecl& global, std::vector<std::int64_t>& values) {
    if (!global.isConst || !global.type.isArray() ||
        global.type.scalar != ScalarKind::Int ||
        global.type.dims.size() != 1 || !global.init ||
        global.init->kind != MirInitKind::List ||
        global.init->children.size() !=
            static_cast<std::size_t>(global.type.dims.front())) {
        return false;
    }
    values.clear();
    values.reserve(global.init->children.size());
    for (const MirInitPtr& child : global.init->children) {
        if (!child || child->kind != MirInitKind::Expr || !child->expr ||
            !isScalarConst(*child->expr)) {
            return false;
        }
        values.push_back(intValue(*child->expr));
    }
    return true;
}

bool matchTableLoad(const MirExpr& expression, const std::string& table,
                    const std::string& induction) {
    return expression.kind == MirExprKind::Load && expression.address &&
           expression.address->name == table &&
           expression.address->indices.size() == 1 &&
           matchInductionLoad(*expression.address->indices.front(), induction);
}

bool inspectTableExpression(const MirExpr& expression, const std::string& table,
                            const std::string& induction, bool& found) {
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->name == table) {
        if (!matchTableLoad(expression, table, induction)) return false;
        found = true;
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            if (!inspectTableExpression(*index, table, induction, found)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        if (!inspectTableExpression(*operand, table, induction, found)) {
            return false;
        }
    }
    return true;
}

bool inspectTableAddress(const MirAddress& address, const std::string& table,
                         const std::string& induction, bool& found) {
    if (address.name == table) return false;
    for (const MirExprPtr& index : address.indices) {
        if (!inspectTableExpression(*index, table, induction, found)) return false;
    }
    return true;
}

bool inspectTableStatement(const MirStmt& statement, const std::string& table,
                           const std::string& induction, bool& found) {
    for (const MirAddress* address : {statement.address.get(),
                                      statement.sourceAddress.get(),
                                      statement.coefficientAddress.get()}) {
        if (address &&
            !inspectTableAddress(*address, table, induction, found)) {
            return false;
        }
    }
    for (const MirExpr* expression : {statement.expr.get(),
                                      statement.secondaryExpr.get(),
                                      statement.condition.get()}) {
        if (expression && !inspectTableExpression(*expression, table,
                                                  induction, found)) {
            return false;
        }
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (!inspectTableExpression(*operand, table, induction, found)) {
            return false;
        }
    }
    std::function<bool(const MirInit&)> inspectInitializer =
        [&](const MirInit& initializer) {
            if (initializer.expr &&
                !inspectTableExpression(*initializer.expr, table, induction,
                                        found)) {
                return false;
            }
            return std::all_of(
                initializer.children.begin(), initializer.children.end(),
                [&](const MirInitPtr& child) {
                    return child && inspectInitializer(*child);
                });
        };
    if (statement.local.init && !inspectInitializer(*statement.local.init)) {
        return false;
    }
    for (const MirStmt* child : {statement.thenStmt.get(),
                                 statement.elseStmt.get(), statement.body.get()}) {
        if (child &&
            !inspectTableStatement(*child, table, induction, found)) {
            return false;
        }
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (!inspectTableStatement(*child, table, induction, found)) return false;
    }
    return true;
}

void replaceTableExpression(MirExprPtr& expression, const std::string& table,
                            const std::string& induction,
                            const std::string& replacement) {
    if (!expression) return;
    if (matchTableLoad(*expression, table, induction)) {
        expression = makeScalarLoad(expression->loc, replacement,
                                    Type::intType());
        return;
    }
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            replaceTableExpression(index, table, induction, replacement);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        replaceTableExpression(operand, table, induction, replacement);
    }
}

void replaceTableStatement(MirStmt& statement, const std::string& table,
                           const std::string& induction,
                           const std::string& replacement) {
    for (MirExprPtr* expression : {&statement.expr, &statement.secondaryExpr,
                                   &statement.condition}) {
        replaceTableExpression(*expression, table, induction, replacement);
    }
    for (MirAddress* address : {statement.address.get(),
                                statement.sourceAddress.get(),
                                statement.coefficientAddress.get()}) {
        if (!address) continue;
        for (MirExprPtr& index : address->indices) {
            replaceTableExpression(index, table, induction, replacement);
        }
    }
    for (MirExprPtr& operand : statement.operands) {
        replaceTableExpression(operand, table, induction, replacement);
    }
    std::function<void(MirInit&)> replaceInitializer =
        [&](MirInit& initializer) {
            replaceTableExpression(initializer.expr, table, induction,
                                   replacement);
            for (MirInitPtr& child : initializer.children) {
                replaceInitializer(*child);
            }
        };
    if (statement.local.init) {
        replaceInitializer(*statement.local.init);
    }
    for (MirStmtPtr* child : {&statement.thenStmt, &statement.elseStmt,
                              &statement.body}) {
        if (*child) {
            replaceTableStatement(**child, table, induction, replacement);
        }
    }
    for (MirStmtPtr& child : statement.statements) {
        replaceTableStatement(*child, table, induction, replacement);
    }
}

bool intervalTableValue(const std::vector<std::int64_t>& values,
                        const IntervalLeaf& leaf, std::int64_t& value) {
    if (leaf.lower < 0 || leaf.upper <= leaf.lower ||
        static_cast<std::size_t>(leaf.upper) > values.size()) {
        return false;
    }
    value = values[static_cast<std::size_t>(leaf.lower)];
    for (std::int64_t index = leaf.lower + 1; index < leaf.upper; ++index) {
        if (values[static_cast<std::size_t>(index)] != value) return false;
    }
    return true;
}

bool propagatePiecewiseTable(MirModule& module, MirFunction& function,
                             MirStmt& loop) {
    if (loop.metadata.find("piecewise_table_propagation") !=
        loop.metadata.end()) {
        return false;
    }
    FixedLoop fixed;
    if (!parseFixedLoop(loop, fixed) || stmtHasCall(loop) ||
        stmtHasBreakOrContinue(loop) || !loop.body ||
        loop.body->kind != MirStmtKind::Block) {
        return false;
    }

    std::size_t partitionIndex = loop.body->statements.size();
    std::vector<IntervalLeaf> leaves;
    for (std::size_t index = 0; index < loop.body->statements.size(); ++index) {
        if (loop.body->statements[index]->kind != MirStmtKind::If) continue;
        std::vector<IntervalLeaf> candidate;
        if (!collectIntervalLeaves(*loop.body->statements[index],
                                   fixed.induction, fixed.lower, fixed.upper,
                                   candidate)) {
            continue;
        }
        std::sort(candidate.begin(), candidate.end(),
                  [](const IntervalLeaf& lhs, const IntervalLeaf& rhs) {
                      return lhs.lower < rhs.lower;
                  });
        std::int64_t cursor = fixed.lower;
        bool complete = true;
        for (const IntervalLeaf& leaf : candidate) {
            if (leaf.lower != cursor) {
                complete = false;
                break;
            }
            cursor = leaf.upper;
        }
        if (complete && cursor == fixed.upper) {
            partitionIndex = index;
            leaves = std::move(candidate);
            break;
        }
    }
    if (partitionIndex == loop.body->statements.size()) return false;

    std::vector<MirStmtPtr> locals;
    std::vector<std::pair<std::string, std::string>> replacements;
    std::set<std::string> names;
    collectFunctionLocalNames(*function.body, names);
    for (const ParameterInfo& parameter : function.params) {
        names.insert(parameter.name);
    }
    for (const MirDecl& global : module.globals) {
        if (names.count(global.name) != 0) continue;
        std::vector<std::int64_t> values;
        if (!readConstantTable(global, values)) continue;
        bool found = false;
        if (!inspectTableStatement(*loop.body, global.name, fixed.induction,
                                   found) ||
            !found) {
            continue;
        }
        std::vector<std::int64_t> leafValues;
        bool uniform = true;
        for (const IntervalLeaf& leaf : leaves) {
            std::int64_t value = 0;
            if (!intervalTableValue(values, leaf, value)) {
                uniform = false;
                break;
            }
            leafValues.push_back(value);
        }
        if (!uniform) continue;

        std::string replacement;
        for (std::size_t suffix = 0;; ++suffix) {
            replacement = "__mc_piecewise_table_value_" +
                          std::to_string(suffix);
            if (!names.count(replacement)) break;
        }
        names.insert(replacement);
        auto local = std::make_unique<MirStmt>();
        local->kind = MirStmtKind::Local;
        local->loc = loop.loc;
        local->local.loc = loop.loc;
        local->local.name = replacement;
        local->local.type = Type::intType();
        local->local.metadata["piecewise_table_source"] = global.name;
        locals.push_back(std::move(local));
        replacements.emplace_back(global.name, replacement);
        for (std::size_t index = 0; index < leaves.size(); ++index) {
            leaves[index].block->statements.push_back(makeScalarStore(
                leaves[index].block->loc, replacement, Type::intType(),
                makeIntConst(leaves[index].block->loc, leafValues[index])));
        }
    }
    if (replacements.empty()) return false;

    loop.body->statements.insert(
        loop.body->statements.begin() +
            static_cast<std::ptrdiff_t>(partitionIndex),
        std::make_move_iterator(locals.begin()),
        std::make_move_iterator(locals.end()));
    for (const auto& replacement : replacements) {
        replaceTableStatement(*loop.body, replacement.first, fixed.induction,
                              replacement.second);
    }
    loop.metadata["piecewise_table_propagation"] =
        "interval-constant-table-v1";
    return true;
}

bool propagatePiecewiseInStmt(MirModule& module, MirFunction& function,
                              MirStmt& statement) {
    bool changed = false;
    if (statement.kind == MirStmtKind::Block) {
        for (std::size_t index = 0; index < statement.statements.size(); ++index) {
            MirStmt& child = *statement.statements[index];
            if (child.kind == MirStmtKind::While &&
                propagatePiecewiseTable(module, function, child)) {
                changed = true;
            }
            changed |= propagatePiecewiseInStmt(module, function, child);
        }
    }
    if (statement.thenStmt) {
        changed |= propagatePiecewiseInStmt(module, function, *statement.thenStmt);
    }
    if (statement.elseStmt) {
        changed |= propagatePiecewiseInStmt(module, function, *statement.elseStmt);
    }
    if (statement.body) {
        changed |= propagatePiecewiseInStmt(module, function, *statement.body);
    }
    return changed;
}

class StaticTableInitPass final : public MirPass {
public:
    std::string name() const override { return "static-table-init"; }

    bool run(MirModule& module) override {
        bool changed = false;
        const auto pureFunctions = analyzePureScalarFunctions(module);
        for (MirFunction& function : module.functions) {
            if (function.body) {
                changed |= materializeInBlock(*function.body, pureFunctions);
                changed |= promoteInBlock(module, function, *function.body);
                changed |= propagatePiecewiseInStmt(module, function,
                                                    *function.body);
            }
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(StaticTableInitPass)

}  // namespace mc::mir_detail

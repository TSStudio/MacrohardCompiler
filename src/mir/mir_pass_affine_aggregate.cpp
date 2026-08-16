#include "mir_pass_support.h"

#include <optional>
#include <set>

namespace mc::mir_detail {
namespace {

struct AdditiveFold {
    MirFunction* function = nullptr;
    std::size_t arrayParameter = 0;
    MirExprPtr extent;
};

struct ElementMap {
    MirFunction* function = nullptr;
    std::size_t arrayParameter = 0;
    MirExprPtr extent;
};

struct PartitionAffine {
    MirFunction* function = nullptr;
    std::size_t arrayParameter = 0;
    MirExprPtr rows;
    MirExprPtr columns;
    std::size_t updatePasses = 1;
};

const MirExpr* arrayArgument(const MirExpr& call, std::size_t parameter) {
    if (call.kind != MirExprKind::Call || parameter >= call.operands.size()) {
        return nullptr;
    }
    const MirExpr* argument = call.operands[parameter].get();
    return argument->kind == MirExprKind::Address && argument->address &&
                   argument->address->indices.empty()
               ? argument
               : nullptr;
}

bool sameExpr(const MirExpr& lhs, const MirExpr& rhs) {
    return sameVectorExpr(lhs, rhs);
}

bool isCanonicalLoop(const MirStmt& stmt, std::string& induction,
                     const MirExpr*& upper) {
    if (!canonicalZeroBasedUnitLoop(stmt, induction) || !stmt.condition ||
        stmt.condition->kind != MirExprKind::Binary ||
        stmt.condition->operands.size() != 2) {
        return false;
    }
    upper = stmt.condition->operands[1].get();
    return upper && !exprHasSideEffects(*upper);
}

bool isIncrement(const MirStmt& stmt, const std::string& induction) {
    std::string step;
    return stmt.kind == MirStmtKind::Store &&
           isScalarAddressOf(stmt.address.get(), induction) &&
           matchStepExpr(stmt.expr.get(), induction, step) && step == "1";
}

const MirStmt* onlyTopLevelLoop(const MirFunction& function) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return nullptr;
    const MirStmt* loop = nullptr;
    std::size_t lastNonNop = function.body->statements.size();
    for (std::size_t index = function.body->statements.size(); index > 0;
         --index) {
        if (function.body->statements[index - 1]->kind != MirStmtKind::Nop) {
            lastNonNop = index - 1;
            break;
        }
    }
    bool sawReturn = false;
    for (std::size_t index = 0; index < function.body->statements.size();
         ++index) {
        const MirStmtPtr& statement = function.body->statements[index];
        if (statement->kind == MirStmtKind::While) {
            if (loop) return nullptr;
            loop = statement.get();
            continue;
        }
        if (statement->kind == MirStmtKind::Return) {
            if (sawReturn || index != lastNonNop) return nullptr;
            sawReturn = true;
            continue;
        }
        if (statement->kind == MirStmtKind::Local ||
            statement->kind == MirStmtKind::Nop) {
            continue;
        }
        return nullptr;
    }
    return loop;
}

bool isArrayLoadAt(const MirExpr* expression, const std::string& array,
                   const MirExpr& index) {
    return expression && expression->kind == MirExprKind::Load &&
           expression->address && expression->address->name == array &&
           expression->address->indices.size() == 1 &&
           sameExpr(*expression->address->indices[0], index);
}

bool matchAdditiveUpdate(const MirStmt& statement,
                         const std::string& accumulator,
                         const std::string& array,
                         const MirExpr& index) {
    if (statement.kind != MirStmtKind::Store ||
        !isScalarAddressOf(statement.address.get(), accumulator) ||
        !statement.expr || statement.expr->kind != MirExprKind::Binary ||
        statement.expr->op != "+" || statement.expr->operands.size() != 2) {
        return false;
    }
    for (int side = 0; side < 2; ++side) {
        if (isLoadOf(statement.expr->operands[side].get(), accumulator) &&
            isArrayLoadAt(statement.expr->operands[1 - side].get(), array,
                          index)) {
            return true;
        }
    }
    return false;
}

bool hasZeroInitialization(const MirFunction& function,
                           const std::string& name) {
    for (const MirStmtPtr& statement : function.body->statements) {
        if (statement->kind == MirStmtKind::Local &&
            statement->local.name == name && statement->local.init &&
            statement->local.init->kind == MirInitKind::Expr &&
            isIntegerConstant(statement->local.init->expr.get(), 0)) {
            return true;
        }
        if (scalarZeroDefinition(*statement, name)) return true;
    }
    return false;
}

bool returnsScalar(const MirFunction& function, const std::string& name) {
    for (auto statement = function.body->statements.rbegin();
         statement != function.body->statements.rend(); ++statement) {
        if ((*statement)->kind == MirStmtKind::Nop) continue;
        return (*statement)->kind == MirStmtKind::Return &&
               isLoadOf((*statement)->expr.get(), name);
    }
    return false;
}

bool matchAdditiveFold(MirFunction& function, AdditiveFold& result) {
    if (!function.body || function.body->kind != MirStmtKind::Block ||
        function.returnType.scalar != ScalarKind::Int ||
        !function.returnType.dims.empty() || stmtHasCall(*function.body)) {
        return false;
    }
    const MirStmt* loop = onlyTopLevelLoop(function);
    std::string induction;
    const MirExpr* upper = nullptr;
    if (!loop || !isCanonicalLoop(*loop, induction, upper) || !loop->body ||
        loop->body->kind != MirStmtKind::Block) {
        return false;
    }
    for (std::size_t parameter = 0; parameter < function.params.size();
         ++parameter) {
        if (function.params[parameter].type.dims.empty()) continue;
        const std::string& array = function.params[parameter].name;
        std::string accumulator;
        bool sawReduction = false;
        bool sawLatch = false;
        for (const MirStmtPtr& statement : loop->body->statements) {
            if (isIncrement(*statement, induction)) {
                if (sawLatch) return false;
                sawLatch = true;
                continue;
            }
            if (statement->kind == MirStmtKind::Nop) continue;
            if (statement->kind != MirStmtKind::Store || !statement->address ||
                !statement->address->indices.empty()) {
                sawReduction = false;
                break;
            }
            const std::string candidate = statement->address->name;
            MirExprPtr index = makeScalarLoad(statement->loc, induction,
                                              Type::intType());
            if (sawReduction ||
                !matchAdditiveUpdate(*statement, candidate, array, *index)) {
                sawReduction = false;
                break;
            }
            accumulator = candidate;
            sawReduction = true;
        }
        if (!sawReduction || !sawLatch ||
            !hasZeroInitialization(function, accumulator) ||
            !returnsScalar(function, accumulator)) {
            continue;
        }
        result = {&function, parameter, cloneMirExpr(*upper)};
        return true;
    }
    return false;
}

void collectArrayAccesses(const MirExpr& expression, const std::string& array,
                          const std::string& induction, int& loads,
                          bool& valid) {
    if (!valid) return;
    if (expression.kind == MirExprKind::Address && expression.address &&
        expression.address->name == array) {
        valid = false;
        return;
    }
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->name == array) {
        if (expression.address->indices.size() != 1 ||
            !isLoadOf(expression.address->indices[0].get(), induction)) {
            valid = false;
            return;
        }
        ++loads;
    }
    if (expression.address) {
        for (const MirExprPtr& index : expression.address->indices) {
            collectArrayAccesses(*index, array, induction, loads, valid);
        }
    }
    for (const MirExprPtr& operand : expression.operands) {
        collectArrayAccesses(*operand, array, induction, loads, valid);
    }
}

bool findMapStore(MirFunction& function, const std::string& array,
                  MirStmt*& loop, MirStmt*& store, MirExprPtr& extent) {
    loop = const_cast<MirStmt*>(onlyTopLevelLoop(function));
    std::string induction;
    const MirExpr* upper = nullptr;
    if (!loop || !isCanonicalLoop(*loop, induction, upper) || !loop->body ||
        loop->body->kind != MirStmtKind::Block || stmtHasCall(*loop)) {
        return false;
    }
    bool sawLatch = false;
    int loads = 0;
    bool valid = true;
    for (MirStmtPtr& statement : loop->body->statements) {
        if (isIncrement(*statement, induction)) {
            if (sawLatch) return false;
            sawLatch = true;
            continue;
        }
        if (statement->kind == MirStmtKind::Local) {
            if (statement->local.init && initHasSideEffects(*statement->local.init)) {
                return false;
            }
            if (statement->local.init && statement->local.init->expr) {
                collectArrayAccesses(*statement->local.init->expr, array, induction,
                                     loads, valid);
            }
            continue;
        }
        if (statement->kind == MirStmtKind::Nop) continue;
        if (statement->kind != MirStmtKind::Store || !statement->address ||
            statement->address->name != array ||
            statement->address->indices.size() != 1 ||
            !isLoadOf(statement->address->indices[0].get(), induction) ||
            !statement->expr || store) {
            return false;
        }
        collectArrayAccesses(*statement->expr, array, induction, loads, valid);
        store = statement.get();
    }
    if (!valid || loads != 1 || !store || !sawLatch) return false;
    extent = cloneMirExpr(*upper);
    return true;
}

bool matchElementMap(MirFunction& function, ElementMap& result) {
    if (!function.returnType.isVoid() || !function.body ||
        function.body->kind != MirStmtKind::Block) {
        return false;
    }
    for (std::size_t parameter = 0; parameter < function.params.size();
         ++parameter) {
        if (function.params[parameter].type.dims.empty()) continue;
        MirStmt* loop = nullptr;
        MirStmt* store = nullptr;
        MirExprPtr extent;
        if (findMapStore(function, function.params[parameter].name, loop, store,
                         extent)) {
            result = {&function, parameter, std::move(extent)};
            return true;
        }
    }
    return false;
}

MirExprPtr expandLocals(const MirExpr& expression,
                        const std::unordered_map<std::string, MirExprPtr>& locals,
                        std::set<std::string>& active) {
    const std::string* loaded = scalarLoadName(&expression);
    if (loaded) {
        auto found = locals.find(*loaded);
        if (found != locals.end() && active.insert(*loaded).second) {
            MirExprPtr result = expandLocals(*found->second, locals, active);
            active.erase(*loaded);
            return result;
        }
    }
    MirExprPtr result = cloneMirExpr(expression);
    if (result->address) {
        for (MirExprPtr& index : result->address->indices) {
            index = expandLocals(*index, locals, active);
        }
    }
    for (MirExprPtr& operand : result->operands) {
        operand = expandLocals(*operand, locals, active);
    }
    return result;
}

MirExprPtr expandedIndex(const MirAddress& address, const MirStmt& body) {
    if (address.indices.size() != 1) return nullptr;
    std::unordered_map<std::string, MirExprPtr> locals;
    for (const MirStmtPtr& statement : body.statements) {
        if (statement->kind == MirStmtKind::Local && statement->local.init &&
            statement->local.init->kind == MirInitKind::Expr &&
            statement->local.init->expr &&
            !exprHasSideEffects(*statement->local.init->expr)) {
            locals.emplace(statement->local.name,
                           cloneMirExpr(*statement->local.init->expr));
        }
    }
    std::set<std::string> active;
    return expandLocals(*address.indices[0], locals, active);
}

bool matchLinearIndex(const MirExpr& expression, const std::string& row,
                      const std::string& column, const MirExpr& width) {
    if (expression.kind != MirExprKind::Binary || expression.op != "+" ||
        expression.operands.size() != 2) {
        return false;
    }
    for (int columnSide = 0; columnSide < 2; ++columnSide) {
        if (!isLoadOf(expression.operands[columnSide].get(), column)) continue;
        const MirExpr* product = expression.operands[1 - columnSide].get();
        if (!product || product->kind != MirExprKind::Binary ||
            product->op != "*" || product->operands.size() != 2) {
            continue;
        }
        for (int rowSide = 0; rowSide < 2; ++rowSide) {
            if (isLoadOf(product->operands[rowSide].get(), row) &&
                sameExpr(*product->operands[1 - rowSide], width)) {
                return true;
            }
        }
    }
    return false;
}

bool extentIsProduct(const MirExpr& extent, const MirExpr& rows,
                     const MirExpr& columns) {
    if (extent.kind != MirExprKind::Binary || extent.op != "*" ||
        extent.operands.size() != 2) {
        return false;
    }
    return (sameExpr(*extent.operands[0], rows) &&
            sameExpr(*extent.operands[1], columns)) ||
           (sameExpr(*extent.operands[1], rows) &&
            sameExpr(*extent.operands[0], columns));
}

bool isZeroDefinition(const MirStmt& statement, const std::string& name) {
    if (statement.kind == MirStmtKind::Local &&
        statement.local.name == name && statement.local.init &&
        statement.local.init->kind == MirInitKind::Expr) {
        return isIntegerConstant(statement.local.init->expr.get(), 0);
    }
    return scalarZeroDefinition(statement, name);
}

bool hasZeroDefinitionInRange(const MirStmt& block, const std::string& name,
                              std::size_t begin, std::size_t end) {
    end = std::min(end, block.statements.size());
    for (std::size_t index = begin; index < end; ++index) {
        if (isZeroDefinition(*block.statements[index], name)) return true;
    }
    return false;
}

bool sameParameterTypes(const MirFunction& lhs, const MirFunction& rhs) {
    if (lhs.params.size() != rhs.params.size()) return false;
    for (std::size_t index = 0; index < lhs.params.size(); ++index) {
        if (lhs.params[index].type.scalar != rhs.params[index].type.scalar ||
            lhs.params[index].type.dims != rhs.params[index].type.dims) {
            return false;
        }
    }
    return true;
}

std::optional<std::size_t> parameterIndex(const MirFunction& function,
                                          const std::string& name) {
    for (std::size_t index = 0; index < function.params.size(); ++index) {
        if (function.params[index].name == name) return index;
    }
    return std::nullopt;
}

MirExprPtr instantiateSummaryExpr(const MirExpr& expression,
                                  const MirFunction& function,
                                  const MirExpr& call) {
    if (expression.kind == MirExprKind::Load && expression.address &&
        expression.address->indices.empty()) {
        std::optional<std::size_t> parameter =
            parameterIndex(function, expression.address->name);
        if (parameter && *parameter < call.operands.size() &&
            function.params[*parameter].type.dims.empty()) {
            return cloneMirExpr(*call.operands[*parameter]);
        }
    }
    MirExprPtr result = cloneMirExpr(expression);
    if (result->address) {
        for (MirExprPtr& index : result->address->indices) {
            index = instantiateSummaryExpr(*index, function, call);
        }
    }
    for (MirExprPtr& operand : result->operands) {
        operand = instantiateSummaryExpr(*operand, function, call);
    }
    return result;
}

bool callArgumentsArePure(const MirExpr& call) {
    return call.kind == MirExprKind::Call &&
           std::all_of(call.operands.begin(), call.operands.end(),
                       [](const MirExprPtr& operand) {
                           return operand && !exprHasSideEffects(*operand);
                       });
}

bool matchPartitionAffine(MirFunction& function, PartitionAffine& result) {
    if (!function.returnType.isVoid() || !function.body ||
        function.body->kind != MirStmtKind::Block || stmtHasCall(*function.body)) {
        return false;
    }
    const MirStmt* outer = onlyTopLevelLoop(function);
    std::string row;
    const MirExpr* rows = nullptr;
    if (!outer || !isCanonicalLoop(*outer, row, rows) || !outer->body ||
        outer->body->kind != MirStmtKind::Block) {
        return false;
    }
    std::vector<std::size_t> loopIndices;
    for (std::size_t index = 0; index < outer->body->statements.size(); ++index) {
        if (outer->body->statements[index]->kind == MirStmtKind::While) {
            loopIndices.push_back(index);
        }
    }
    if (loopIndices.size() < 2) return false;
    const MirStmt* reduceLoop =
        outer->body->statements[loopIndices[0]].get();
    std::string reduceColumn;
    const MirExpr* reduceWidth = nullptr;
    if (!isCanonicalLoop(*reduceLoop, reduceColumn, reduceWidth) ||
        !reduceLoop->body || reduceLoop->body->kind != MirStmtKind::Block) {
        return false;
    }

    for (std::size_t parameter = 0; parameter < function.params.size();
         ++parameter) {
        if (function.params[parameter].type.dims.empty()) continue;
        const std::string& array = function.params[parameter].name;
        std::string accumulator;
        const MirStmt* reduction = nullptr;
        bool sawReduceLatch = false;
        for (const MirStmtPtr& statement : reduceLoop->body->statements) {
            if (isIncrement(*statement, reduceColumn)) {
                if (sawReduceLatch) {
                    reduction = nullptr;
                    break;
                }
                sawReduceLatch = true;
                continue;
            }
            if (statement->kind == MirStmtKind::Nop) {
                continue;
            }
            if (reduction || statement->kind != MirStmtKind::Store ||
                !statement->address || !statement->address->indices.empty() ||
                !statement->expr ||
                statement->expr->kind != MirExprKind::Binary ||
                statement->expr->op != "+" ||
                statement->expr->operands.size() != 2) {
                reduction = nullptr;
                break;
            }
            accumulator = statement->address->name;
            const MirExpr* element = nullptr;
            if (isLoadOf(statement->expr->operands[0].get(), accumulator)) {
                element = statement->expr->operands[1].get();
            } else if (isLoadOf(statement->expr->operands[1].get(), accumulator)) {
                element = statement->expr->operands[0].get();
            }
            if (!element || element->kind != MirExprKind::Load ||
                !element->address || element->address->name != array) {
                reduction = nullptr;
                break;
            }
            MirExprPtr index = expandedIndex(*element->address, *reduceLoop->body);
            if (!index ||
                !matchLinearIndex(*index, row, reduceColumn, *reduceWidth)) {
                reduction = nullptr;
                break;
            }
            reduction = statement.get();
        }
        if (!reduction || !sawReduceLatch ||
            !hasZeroDefinitionInRange(*outer->body, accumulator, 0,
                                      loopIndices[0]) ||
            !hasZeroDefinitionInRange(*outer->body, reduceColumn, 0,
                                      loopIndices[0])) {
            continue;
        }

        std::set<std::string> updateColumns;
        bool validUpdates = true;
        for (std::size_t updateIndex = 1; updateIndex < loopIndices.size();
             ++updateIndex) {
            const MirStmt* updateLoop =
                outer->body->statements[loopIndices[updateIndex]].get();
            std::string updateColumn;
            const MirExpr* updateWidth = nullptr;
            if (!isCanonicalLoop(*updateLoop, updateColumn, updateWidth) ||
                !sameExpr(*reduceWidth, *updateWidth) || !updateLoop->body ||
                updateLoop->body->kind != MirStmtKind::Block ||
                !hasZeroDefinitionInRange(
                    *outer->body, updateColumn,
                    loopIndices[updateIndex - 1] + 1,
                    loopIndices[updateIndex])) {
                validUpdates = false;
                break;
            }
            const MirStmt* update = nullptr;
            bool sawUpdateLatch = false;
            for (const MirStmtPtr& statement : updateLoop->body->statements) {
                if (isIncrement(*statement, updateColumn)) {
                    if (sawUpdateLatch) {
                        update = nullptr;
                        break;
                    }
                    sawUpdateLatch = true;
                    continue;
                }
                if (statement->kind == MirStmtKind::Nop ||
                    statement->kind == MirStmtKind::Local) {
                    continue;
                }
                if (update || statement->kind != MirStmtKind::Store ||
                    !statement->address || statement->address->name != array ||
                    !statement->expr ||
                    statement->expr->kind != MirExprKind::Binary ||
                    statement->expr->op != "-" ||
                    statement->expr->operands.size() != 2 ||
                    statement->address->indices.size() != 1 ||
                    !isLoadOf(statement->expr->operands[1].get(), accumulator)) {
                    update = nullptr;
                    break;
                }
                MirExprPtr storedIndex =
                    expandedIndex(*statement->address, *updateLoop->body);
                const MirExpr* old = statement->expr->operands[0].get();
                if (!storedIndex ||
                    !matchLinearIndex(*storedIndex, row, updateColumn, *updateWidth) ||
                    !isArrayLoadAt(old, array, *statement->address->indices[0])) {
                    update = nullptr;
                    break;
                }
                update = statement.get();
            }
            if (!update || !sawUpdateLatch) {
                validUpdates = false;
                break;
            }
            updateColumns.insert(updateColumn);
        }
        if (!validUpdates) continue;

        bool sawOuterLatch = false;
        bool validOuterBody = true;
        for (std::size_t index = 0; index < outer->body->statements.size(); ++index) {
            const MirStmt& statement = *outer->body->statements[index];
            if (std::find(loopIndices.begin(), loopIndices.end(), index) !=
                    loopIndices.end() ||
                statement.kind == MirStmtKind::Nop ||
                statement.kind == MirStmtKind::Local ||
                isZeroDefinition(statement, accumulator) ||
                isZeroDefinition(statement, reduceColumn) ||
                std::any_of(updateColumns.begin(), updateColumns.end(),
                            [&](const std::string& column) {
                                return isZeroDefinition(statement, column);
                            })) {
                continue;
            }
            if (isIncrement(statement, row) && !sawOuterLatch) {
                sawOuterLatch = true;
                continue;
            }
            validOuterBody = false;
            break;
        }
        if (!validOuterBody || !sawOuterLatch) continue;
        result = {&function, parameter, cloneMirExpr(*rows),
                  cloneMirExpr(*reduceWidth), loopIndices.size() - 1};
        return true;
    }
    return false;
}

MirExprPtr* directCallSlot(MirStmt& statement) {
    if (statement.kind == MirStmtKind::Eval && statement.expr &&
        statement.expr->kind == MirExprKind::Call) {
        return &statement.expr;
    }
    if (statement.kind == MirStmtKind::Local && statement.local.init &&
        statement.local.init->kind == MirInitKind::Expr &&
        statement.local.init->expr &&
        statement.local.init->expr->kind == MirExprKind::Call) {
        return &statement.local.init->expr;
    }
    if (statement.kind == MirStmtKind::Store && statement.expr &&
        statement.expr->kind == MirExprKind::Call) {
        return &statement.expr;
    }
    return nullptr;
}

MirExpr* findFoldCall(MirExpr* expression,
                      const std::unordered_map<std::string, AdditiveFold>& folds) {
    if (!expression) return nullptr;
    if (expression->kind == MirExprKind::Call &&
        folds.count(expression->callee)) {
        return expression;
    }
    MirExpr* found = nullptr;
    for (MirExprPtr& operand : expression->operands) {
        MirExpr* candidate = findFoldCall(operand.get(), folds);
        if (!candidate) continue;
        if (found) return nullptr;
        found = candidate;
    }
    return found;
}

MirExpr* findFoldCall(MirStmt& statement,
                      const std::unordered_map<std::string, AdditiveFold>& folds) {
    if (statement.kind == MirStmtKind::Local && statement.local.init &&
        statement.local.init->kind == MirInitKind::Expr) {
        return findFoldCall(statement.local.init->expr.get(), folds);
    }
    return findFoldCall(statement.expr.get(), folds);
}

bool expressionContains(const MirExpr& expression, const MirExpr* target) {
    if (&expression == target) return true;
    return std::any_of(expression.operands.begin(), expression.operands.end(),
                       [&](const MirExprPtr& operand) {
                           return expressionContains(*operand, target);
                       });
}

bool foldContextIsSafe(const MirExpr& expression, const MirExpr* target) {
    if (&expression == target) return true;
    if ((expression.kind == MirExprKind::Binary &&
         (expression.op == "&&" || expression.op == "||")) ||
        expression.kind == MirExprKind::Select) {
        return false;
    }
    const MirExpr* containing = nullptr;
    for (const MirExprPtr& operand : expression.operands) {
        if (expressionContains(*operand, target)) {
            if (containing) return false;
            containing = operand.get();
        } else if (exprHasSideEffects(*operand)) {
            return false;
        }
    }
    return containing && foldContextIsSafe(*containing, target);
}

bool foldContextIsSafe(const MirStmt& statement, const MirExpr* target) {
    const MirExpr* root = statement.expr.get();
    if (statement.kind == MirStmtKind::Local && statement.local.init &&
        statement.local.init->kind == MirInitKind::Expr) {
        root = statement.local.init->expr.get();
    }
    return root && foldContextIsSafe(*root, target);
}

bool sameArguments(const MirExpr& lhs, const MirExpr& rhs) {
    if (lhs.operands.size() != rhs.operands.size()) return false;
    for (std::size_t index = 0; index < lhs.operands.size(); ++index) {
        if (!sameExpr(*lhs.operands[index], *rhs.operands[index])) return false;
    }
    return true;
}

bool observedAfter(const MirStmt& block, std::size_t statementIndex,
                   const std::string& object) {
    for (std::size_t index = statementIndex + 1;
         index < block.statements.size(); ++index) {
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*block.statements[index], reads, writes);
        if (reads.count(object) || writes.count(object)) return true;
    }
    return false;
}

std::string uniqueName(const MirModule& module, const std::string& base) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& function : module.functions) names.insert(function.name);
    for (std::size_t suffix = 0;; ++suffix) {
        std::string candidate =
            suffix == 0 ? base : base + "_" + std::to_string(suffix);
        if (!names.count(candidate)) return candidate;
    }
}

MirFunction makeAggregateVersion(const MirModule& module,
                                 const ElementMap& summary,
                                 const std::string& name) {
    MirFunction version;
    version.loc = summary.function->loc;
    version.name = name;
    version.returnType = Type::intType();
    version.params = summary.function->params;
    version.body = cloneMirStmt(*summary.function->body);
    version.metadata = summary.function->metadata;
    version.metadata["producer_consumer_deforestation"] =
        "pure-map-additive-fold";

    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const ParameterInfo& parameter : version.params) {
        names.insert(parameter.name);
    }
    collectDeclaredNames(*version.body, names);
    std::string accumulator = "__macrohard_map_sum";
    for (std::size_t suffix = 0; names.count(accumulator); ++suffix) {
        accumulator = "__macrohard_map_sum_" + std::to_string(suffix + 1);
    }

    MirStmt* loop = nullptr;
    MirStmt* store = nullptr;
    MirExprPtr extent;
    if (!findMapStore(version,
                      version.params[summary.arrayParameter].name, loop, store,
                      extent)) {
        throw std::runtime_error("failed to clone proven element map");
    }
    MirStmtPtr local = std::make_unique<MirStmt>();
    local->kind = MirStmtKind::Local;
    local->loc = version.loc;
    local->local.loc = version.loc;
    local->local.name = accumulator;
    local->local.type = Type::intType();
    local->local.init = std::make_unique<MirInit>();
    local->local.init->kind = MirInitKind::Expr;
    local->local.init->loc = version.loc;
    local->local.init->expr = makeIntConst(version.loc, 0);
    version.body->statements.insert(version.body->statements.begin(),
                                    std::move(local));

    MirExprPtr contribution = std::move(store->expr);
    store->address = std::make_unique<MirAddress>();
    store->address->loc = store->loc;
    store->address->name = accumulator;
    store->address->type = Type::intType();
    store->expr = makeBinaryExpr(
        store->loc, "+",
        makeScalarLoad(store->loc, accumulator, Type::intType()),
        std::move(contribution));
    store->metadata["producer_consumer_deforestation"] =
        "map-store-to-reduction";

    for (auto statement = version.body->statements.rbegin();
         statement != version.body->statements.rend(); ++statement) {
        if ((*statement)->kind == MirStmtKind::Nop) continue;
        if ((*statement)->kind == MirStmtKind::Return) {
            **statement = MirStmt{};
            (*statement)->kind = MirStmtKind::Nop;
        }
        break;
    }

    MirStmtPtr result = std::make_unique<MirStmt>();
    result->kind = MirStmtKind::Return;
    result->loc = version.loc;
    result->expr =
        makeScalarLoad(version.loc, accumulator, Type::intType());
    version.body->statements.push_back(std::move(result));
    return version;
}

bool optimizeBlock(
    MirModule& module, MirStmt& block,
    const std::unordered_map<std::string, AdditiveFold>& folds,
    const std::unordered_map<std::string, ElementMap>& maps,
    const std::unordered_map<std::string, PartitionAffine>& partitions,
    std::unordered_map<std::string, std::string>& aggregateVersions,
    std::vector<MirFunction>& generated) {
    if (block.kind != MirStmtKind::Block) return false;
    bool changed = false;
    for (std::size_t foldIndex = 0; foldIndex < block.statements.size();
         ++foldIndex) {
        MirExpr* foldCall = findFoldCall(*block.statements[foldIndex], folds);
        if (!foldCall) continue;
        const AdditiveFold& fold = folds.at(foldCall->callee);
        const MirExpr* foldArray = arrayArgument(*foldCall, fold.arrayParameter);
        if (!foldArray || !callArgumentsArePure(*foldCall) ||
            !foldContextIsSafe(*block.statements[foldIndex], foldCall) ||
            observedAfter(block, foldIndex, foldArray->address->name)) {
            continue;
        }
        MirExprPtr instantiatedFoldExtent =
            instantiateSummaryExpr(*fold.extent, *fold.function, *foldCall);

        std::size_t partitionIndex = foldIndex;
        std::size_t mapIndex = foldIndex;
        while (partitionIndex > 0) {
            --partitionIndex;
            MirStmt& candidate = *block.statements[partitionIndex];
            if (candidate.kind == MirStmtKind::Nop) continue;
            MirExprPtr* slot = directCallSlot(candidate);
            if (!slot || partitions.count((*slot)->callee) == 0) break;
            const PartitionAffine& partition = partitions.at((*slot)->callee);
            const MirExpr* partitionArray =
                arrayArgument(**slot, partition.arrayParameter);
            MirExprPtr instantiatedRows =
                instantiateSummaryExpr(*partition.rows, *partition.function, **slot);
            MirExprPtr instantiatedColumns =
                instantiateSummaryExpr(*partition.columns, *partition.function, **slot);
            if (!partitionArray ||
                !callArgumentsArePure(**slot) ||
                !sameExpr(*partitionArray, *foldArray) ||
                !extentIsProduct(*instantiatedFoldExtent, *instantiatedRows,
                                 *instantiatedColumns)) {
                break;
            }
            MirExprPtr original = cloneMirExpr(*foldCall);
            MirExprPtr totalColumns = std::move(instantiatedColumns);
            if (partition.updatePasses != 1) {
                totalColumns = makeBinaryExpr(
                    candidate.loc, "*",
                    makeIntConst(candidate.loc,
                                 static_cast<std::int64_t>(partition.updatePasses)),
                    std::move(totalColumns));
            }
            MirExprPtr factor = makeBinaryExpr(
                candidate.loc, "-", makeIntConst(candidate.loc, 1),
                std::move(totalColumns));
            *foldCall = MirExpr{};
            foldCall->kind = MirExprKind::Binary;
            foldCall->loc = original->loc;
            foldCall->type = Type::intType();
            foldCall->op = "*";
            foldCall->operands.push_back(std::move(factor));
            foldCall->operands.push_back(std::move(original));
            foldCall->metadata["affine_aggregate_propagation"] =
                "partition-sum-coefficient";
            foldCall->metadata["partition_update_passes"] =
                std::to_string(partition.updatePasses);
            candidate = MirStmt{};
            candidate.kind = MirStmtKind::Nop;
            candidate.metadata["affine_aggregate_propagation"] =
                "dead-partition-writeback";
            foldCall =
                findFoldCall(*block.statements[foldIndex], folds);
            foldArray =
                foldCall ? arrayArgument(*foldCall, fold.arrayParameter) : nullptr;
            mapIndex = partitionIndex;
            changed = true;
            break;
        }
        if (!foldCall) continue;

        while (mapIndex > 0) {
            --mapIndex;
            MirStmt& candidate = *block.statements[mapIndex];
            if (candidate.kind == MirStmtKind::Nop) continue;
            MirExprPtr* slot = directCallSlot(candidate);
            if (!slot || maps.count((*slot)->callee) == 0) break;
            const ElementMap& map = maps.at((*slot)->callee);
            const MirExpr* mapArray = arrayArgument(**slot, map.arrayParameter);
            MirExprPtr instantiatedMapExtent =
                instantiateSummaryExpr(*map.extent, *map.function, **slot);
            if (!foldArray || !mapArray || !sameExpr(*mapArray, *foldArray) ||
                !callArgumentsArePure(**slot) ||
                !sameExpr(*instantiatedMapExtent, *instantiatedFoldExtent) ||
                !sameParameterTypes(*map.function, *fold.function) ||
                !sameArguments(**slot, *foldCall)) {
                break;
            }
            std::string versionName;
            auto existing = aggregateVersions.find(map.function->name);
            if (existing == aggregateVersions.end()) {
                versionName =
                    uniqueName(module, "__macrohard_map_reduce_" + map.function->name);
                aggregateVersions.emplace(map.function->name, versionName);
                generated.push_back(
                    makeAggregateVersion(module, map, versionName));
            } else {
                versionName = existing->second;
            }
            foldCall->callee = versionName;
            foldCall->metadata["producer_consumer_deforestation"] =
                "pure-map-additive-fold";
            candidate = MirStmt{};
            candidate.kind = MirStmtKind::Nop;
            candidate.metadata["producer_consumer_deforestation"] =
                "elided-materializing-map";
            changed = true;
            break;
        }
    }

    for (MirStmtPtr& statement : block.statements) {
        if (statement->thenStmt) {
            changed |= optimizeBlock(module, *statement->thenStmt, folds, maps,
                                     partitions, aggregateVersions, generated);
        }
        if (statement->elseStmt) {
            changed |= optimizeBlock(module, *statement->elseStmt, folds, maps,
                                     partitions, aggregateVersions, generated);
        }
        if (statement->body) {
            changed |= optimizeBlock(module, *statement->body, folds, maps,
                                     partitions, aggregateVersions, generated);
        }
    }
    return changed;
}

bool hasActiveNameShadow(const MirStmt& statement,
                         const std::set<std::string>& inherited) {
    if (statement.kind == MirStmtKind::Block) {
        std::set<std::string> active = inherited;
        for (const MirStmtPtr& child : statement.statements) {
            if (child->kind == MirStmtKind::Local) {
                if (active.count(child->local.name) != 0) return true;
                active.insert(child->local.name);
            }
            if (hasActiveNameShadow(*child, active)) return true;
        }
        return false;
    }
    for (const MirStmt* child :
         {statement.thenStmt.get(), statement.elseStmt.get(),
          statement.body.get()}) {
        if (child && hasActiveNameShadow(*child, inherited)) return true;
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (hasActiveNameShadow(*child, inherited)) return true;
    }
    return false;
}

class AffineAggregatePropagationPass final : public MirPass {
public:
    std::string name() const override {
        return "affine-aggregate-propagation";
    }

    bool run(MirModule& module) override {
        std::unordered_map<std::string, AdditiveFold> folds;
        std::unordered_map<std::string, ElementMap> maps;
        std::unordered_map<std::string, PartitionAffine> partitions;
        for (MirFunction& function : module.functions) {
            std::set<std::string> globalNames;
            for (const MirDecl& global : module.globals) {
                globalNames.insert(global.name);
            }
            std::set<std::string> parameterNames;
            bool ambiguous = false;
            for (const ParameterInfo& parameter : function.params) {
                ambiguous |= !parameterNames.insert(parameter.name).second ||
                             globalNames.count(parameter.name) != 0;
            }
            std::set<std::string> inherited = globalNames;
            inherited.insert(parameterNames.begin(), parameterNames.end());
            ambiguous |= function.body &&
                         hasActiveNameShadow(*function.body, inherited);
            if (ambiguous) continue;
            AdditiveFold fold;
            if (matchAdditiveFold(function, fold)) {
                folds.emplace(function.name, std::move(fold));
            }
            ElementMap map;
            if (matchElementMap(function, map)) {
                maps.emplace(function.name, std::move(map));
            }
            PartitionAffine partition;
            if (matchPartitionAffine(function, partition)) {
                partitions.emplace(function.name, std::move(partition));
            }
        }
        if (folds.empty()) return false;

        bool changed = false;
        std::unordered_map<std::string, std::string> aggregateVersions;
        std::vector<MirFunction> generated;
        const std::size_t sourceFunctions = module.functions.size();
        for (std::size_t index = 0; index < sourceFunctions; ++index) {
            MirFunction& function = module.functions[index];
            if (function.body) {
                changed |= optimizeBlock(module, *function.body, folds, maps,
                                         partitions, aggregateVersions, generated);
            }
        }
        for (MirFunction& function : generated) {
            module.functions.push_back(std::move(function));
        }
        if (changed) {
            module.metadata["affine_aggregate_propagation"] =
                "closed-use-map-fold-v1";
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(AffineAggregatePropagationPass)

}  // namespace mc::mir_detail

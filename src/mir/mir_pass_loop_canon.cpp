#include "mir_pass_support.h"

namespace mc::mir_detail {

MirStmt* lastStmtInBody(MirStmt* body) {
    if (!body || body->kind == MirStmtKind::Nop) return nullptr;
    if (body->kind == MirStmtKind::Block) {
        for (auto statement = body->statements.rbegin();
             statement != body->statements.rend(); ++statement) {
            if (MirStmt* tail = lastStmtInBody(statement->get())) return tail;
        }
        return nullptr;
    }
    return body;
}

void collectCanonicalPredecessors(MirStmt& statement,
                                  std::vector<MirStmt*>& result,
                                  bool includeLocals = true) {
    if (statement.kind == MirStmtKind::Nop) return;
    if (statement.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement.statements) {
            if (stmtHasCall(*child)) result.clear();
            collectCanonicalPredecessors(*child, result, false);
        }
        return;
    }
    if (!includeLocals && statement.kind == MirStmtKind::Local) return;
    result.push_back(&statement);
}

bool hasTimingBoundaryCall(const MirExpr* expression) {
    if (!expression) return false;
    if (expression->kind == MirExprKind::Call &&
        (expression->callee == "starttime" ||
         expression->callee == "stoptime")) {
        return true;
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (hasTimingBoundaryCall(index.get())) return true;
        }
    }
    return std::any_of(
        expression->operands.begin(), expression->operands.end(),
        [](const MirExprPtr& operand) {
            return hasTimingBoundaryCall(operand.get());
        });
}

bool hasTimingBoundaryCall(const MirInit* initializer) {
    if (!initializer) return false;
    if (hasTimingBoundaryCall(initializer->expr.get())) return true;
    return std::any_of(
        initializer->children.begin(), initializer->children.end(),
        [](const MirInitPtr& child) {
            return hasTimingBoundaryCall(child.get());
        });
}

bool hasTimingBoundaryCall(const MirStmt& statement) {
    if (hasTimingBoundaryCall(statement.local.init.get()) ||
        hasTimingBoundaryCall(statement.expr.get()) ||
        hasTimingBoundaryCall(statement.secondaryExpr.get()) ||
        hasTimingBoundaryCall(statement.condition.get())) {
        return true;
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (hasTimingBoundaryCall(operand.get())) return true;
    }
    auto addressHasTimingCall = [](const std::unique_ptr<MirAddress>& address) {
        return address && std::any_of(
                              address->indices.begin(), address->indices.end(),
                              [](const MirExprPtr& index) {
                                  return hasTimingBoundaryCall(index.get());
                              });
    };
    if (addressHasTimingCall(statement.address) ||
        addressHasTimingCall(statement.sourceAddress) ||
        addressHasTimingCall(statement.coefficientAddress)) {
        return true;
    }
    if (statement.thenStmt && hasTimingBoundaryCall(*statement.thenStmt)) {
        return true;
    }
    if (statement.elseStmt && hasTimingBoundaryCall(*statement.elseStmt)) {
        return true;
    }
    if (statement.body && hasTimingBoundaryCall(*statement.body)) return true;
    return std::any_of(
        statement.statements.begin(), statement.statements.end(),
        [](const MirStmtPtr& child) {
            return hasTimingBoundaryCall(*child);
        });
}

bool markLoopCanonInBlock(MirStmt& block,
                          const std::set<std::string>& inheritedLocals);

bool clearLoopAnalysisMetadata(MirStmt& stmt) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::While) {
        static const char* keys[] = {"canonical", "induction", "lower",
                                     "bound_op", "upper", "step",
                                     "parallel_candidate", "parallel_reason"};
        for (const char* key : keys) changed |= stmt.metadata.erase(key) != 0;
    }
    if (stmt.thenStmt) changed |= clearLoopAnalysisMetadata(*stmt.thenStmt);
    if (stmt.elseStmt) changed |= clearLoopAnalysisMetadata(*stmt.elseStmt);
    if (stmt.body) changed |= clearLoopAnalysisMetadata(*stmt.body);
    for (MirStmtPtr& child : stmt.statements) {
        changed |= clearLoopAnalysisMetadata(*child);
    }
    return changed;
}

struct InductionPathCounts {
    std::set<unsigned> normal;
    std::set<unsigned> continued;
    bool valid = true;
};

unsigned incrementPathCount(unsigned count) {
    return std::min(2U, count + 1);
}

bool containsReturn(const MirStmt& statement) {
    if (statement.kind == MirStmtKind::Return) return true;
    if (statement.thenStmt && containsReturn(*statement.thenStmt)) return true;
    if (statement.elseStmt && containsReturn(*statement.elseStmt)) return true;
    if (statement.body && containsReturn(*statement.body)) return true;
    return std::any_of(statement.statements.begin(), statement.statements.end(),
                       [](const MirStmtPtr& child) {
                           return containsReturn(*child);
                       });
}

InductionPathCounts inductionPathCounts(const MirStmt& statement,
                                        const std::string& induction,
                                        const std::string& step,
                                        const std::set<unsigned>& incoming) {
    InductionPathCounts result;
    if (statement.kind == MirStmtKind::Nop ||
        statement.kind == MirStmtKind::Local ||
        statement.kind == MirStmtKind::Eval) {
        result.normal = incoming;
        return result;
    }
    if (statement.kind == MirStmtKind::Store) {
        if (!statement.address || statement.address->indices.size() != 0 ||
            statement.address->name != induction) {
            result.normal = incoming;
            return result;
        }
        std::string actualStep;
        if (!matchStepExpr(statement.expr.get(), induction, actualStep) ||
            actualStep != step) {
            result.valid = false;
            return result;
        }
        for (unsigned count : incoming) {
            result.normal.insert(incrementPathCount(count));
        }
        return result;
    }
    if (statement.kind == MirStmtKind::Continue) {
        result.continued = incoming;
        return result;
    }
    if (statement.kind == MirStmtKind::Block) {
        result.normal = incoming;
        for (const MirStmtPtr& child : statement.statements) {
            InductionPathCounts childResult = inductionPathCounts(
                *child, induction, step, result.normal);
            if (!childResult.valid) {
                result.valid = false;
                return result;
            }
            result.continued.insert(childResult.continued.begin(),
                                    childResult.continued.end());
            result.normal = std::move(childResult.normal);
        }
        return result;
    }
    if (statement.kind == MirStmtKind::If && statement.condition &&
        statement.thenStmt) {
        InductionPathCounts thenResult = inductionPathCounts(
            *statement.thenStmt, induction, step, incoming);
        InductionPathCounts elseResult;
        if (statement.elseStmt) {
            elseResult = inductionPathCounts(*statement.elseStmt, induction,
                                             step, incoming);
        } else {
            elseResult.normal = incoming;
        }
        result.valid = thenResult.valid && elseResult.valid;
        result.normal = std::move(thenResult.normal);
        result.normal.insert(elseResult.normal.begin(), elseResult.normal.end());
        result.continued = std::move(thenResult.continued);
        result.continued.insert(elseResult.continued.begin(),
                                elseResult.continued.end());
        return result;
    }
    if ((statement.kind == MirStmtKind::While ||
         statement.kind == MirStmtKind::VectorMulAdd ||
         statement.kind == MirStmtKind::VectorFill ||
         statement.kind == MirStmtKind::VectorAxpy ||
         statement.kind == MirStmtKind::VectorDivAdd ||
         statement.kind == MirStmtKind::ParallelFor) &&
        scalarStoreCount(statement, induction) == 0 &&
        !containsReturn(statement)) {
        result.normal = incoming;
        return result;
    }
    result.valid = false;
    return result;
}

bool hasExactlyOneInductionUpdatePerIteration(const MirStmt& body,
                                              const std::string& induction,
                                              const std::string& step) {
    const InductionPathCounts paths =
        inductionPathCounts(body, induction, step, {0});
    if (!paths.valid || (paths.normal.empty() && paths.continued.empty())) {
        return false;
    }
    return std::all_of(paths.normal.begin(), paths.normal.end(),
                       [](unsigned count) { return count == 1; }) &&
           std::all_of(paths.continued.begin(), paths.continued.end(),
                       [](unsigned count) { return count == 1; });
}

bool tryMarkLoopCanon(MirStmt& stmt, MirStmt* previous,
                      const std::set<std::string>& visibleLocals,
                      bool crossedCall) {
    std::string iv;
    const MirExpr* lower = nullptr;
    bool candidateDeclaresInduction = false;
    if (previous != nullptr && previous->kind == MirStmtKind::Store && previous->address &&
        previous->address->indices.empty()) {
        iv = previous->address->name;
        lower = previous->expr.get();
    } else if (previous != nullptr && previous->kind == MirStmtKind::Local &&
               previous->local.type.isScalar() && previous->local.init &&
               previous->local.init->kind == MirInitKind::Expr && previous->local.init->expr) {
        iv = previous->local.name;
        lower = previous->local.init->expr.get();
        candidateDeclaresInduction = true;
    }
    const bool inductionIsLocal =
        candidateDeclaresInduction || visibleLocals.count(iv) != 0;
    if (crossedCall && !inductionIsLocal) return false;
    if (stmt.kind == MirStmtKind::While && !iv.empty() && lower != nullptr) {
        std::string op;
        std::string bound;
        std::string step;
        MirStmt* tail = lastStmtInBody(stmt.body.get());
        if (matchLoopCondition(stmt.condition.get(), iv, op, bound) && tail != nullptr &&
            tail->kind == MirStmtKind::Store && isScalarAddressOf(tail->address.get(), iv) &&
            matchStepExpr(tail->expr.get(), iv, step) &&
            hasExactlyOneInductionUpdatePerIteration(*stmt.body, iv, step) &&
            (candidateDeclaresInduction || !stmtHasCall(*stmt.body))) {
            std::set<std::string> bodyLocals;
            collectDeclaredNames(*stmt.body, bodyLocals);
            if (bodyLocals.count(iv) != 0) return false;
            stmt.metadata["canonical"] = "true";
            stmt.metadata["induction"] = iv;
            stmt.metadata["lower"] = exprSummary(*lower);
            stmt.metadata["bound_op"] = op;
            stmt.metadata["upper"] = bound;
            stmt.metadata["step"] = step;
            return true;
        }
    }
    return false;
}

bool markLoopCanonStmt(MirStmt& stmt,
                       const std::set<std::string>& visibleLocals) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        changed |= markLoopCanonInBlock(stmt, visibleLocals);
    }
    if (stmt.thenStmt) {
        changed |= markLoopCanonStmt(*stmt.thenStmt, visibleLocals);
    }
    if (stmt.elseStmt) {
        changed |= markLoopCanonStmt(*stmt.elseStmt, visibleLocals);
    }
    if (stmt.body) {
        changed |= markLoopCanonStmt(*stmt.body, visibleLocals);
    }
    return changed;
}

bool markLoopCanonInBlock(MirStmt& block,
                          const std::set<std::string>& inheritedLocals) {
    bool changed = false;
    std::set<std::string> visibleLocals = inheritedLocals;
    for (std::size_t i = 0; i < block.statements.size(); ++i) {
        MirStmt& stmt = *block.statements[i];
        if (stmt.kind == MirStmtKind::While) {
            bool stop = false;
            bool crossedCall = false;
            for (std::size_t j = i; j > 0; --j) {
                if (hasTimingBoundaryCall(*block.statements[j - 1])) break;
                std::vector<MirStmt*> candidates;
                collectCanonicalPredecessors(*block.statements[j - 1], candidates);
                for (auto candidate = candidates.rbegin();
                     candidate != candidates.rend(); ++candidate) {
                    if (tryMarkLoopCanon(stmt, *candidate, visibleLocals,
                                         crossedCall)) {
                        changed = true;
                        stop = true;
                        break;
                    }
                    if ((*candidate)->kind != MirStmtKind::Local &&
                        (*candidate)->kind != MirStmtKind::Store &&
                        (*candidate)->kind != MirStmtKind::Eval) {
                        stop = true;
                        break;
                    }
                }
                if (stop) break;
                crossedCall |= stmtHasCall(*block.statements[j - 1]);
            }
        }
        changed |= markLoopCanonStmt(stmt, visibleLocals);
        if (stmt.kind == MirStmtKind::Local && stmt.local.type.isScalar()) {
            visibleLocals.insert(stmt.local.name);
        }
    }
    return changed;
}

class LoopCanonPass final : public MirPass {
public:
    std::string name() const override { return "loop-canon"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& fn : module.functions) {
            if (fn.body) {
                std::set<std::string> visibleLocals;
                for (const ParameterInfo& parameter : fn.params) {
                    if (parameter.type.isScalar()) {
                        visibleLocals.insert(parameter.name);
                    }
                }
                changed |= clearLoopAnalysisMetadata(*fn.body);
                changed |= markLoopCanonInBlock(*fn.body, visibleLocals);
            }
        }
        return changed;
    }
};

enum class GuardClampDirection {
    Lower,
    Upper,
};

struct MonotonicGuardClamp {
    GuardClampDirection direction = GuardClampDirection::Lower;
    MirExprPtr exclusiveBoundary;
};

bool speculatableGuardBoundary(const MirExpr& expression) {
    if (expression.kind == MirExprKind::Const) return true;
    if (expression.kind == MirExprKind::Load) {
        return expression.address && expression.address->indices.empty();
    }
    if (expression.kind == MirExprKind::Unary ||
        expression.kind == MirExprKind::Cast) {
        return expression.operands.size() == 1 &&
               speculatableGuardBoundary(*expression.operands.front());
    }
    if (expression.kind != MirExprKind::Binary ||
        expression.operands.size() != 2 || expression.op == "/" ||
        expression.op == "%" || expression.op == "&&" ||
        expression.op == "||") {
        return false;
    }
    return speculatableGuardBoundary(*expression.operands[0]) &&
           speculatableGuardBoundary(*expression.operands[1]);
}

MirExprPtr makeSelectExpr(SourceLocation loc, MirExprPtr condition,
                          MirExprPtr ifTrue, MirExprPtr ifFalse) {
    auto selected = std::make_unique<MirExpr>();
    selected->kind = MirExprKind::Select;
    selected->loc = loc;
    selected->type = Type::intType();
    selected->operands.push_back(std::move(condition));
    selected->operands.push_back(std::move(ifTrue));
    selected->operands.push_back(std::move(ifFalse));
    return selected;
}

MirExprPtr makeExclusiveBoundary(SourceLocation loc, const MirExpr& boundary,
                                 bool increment) {
    MirExprPtr result = cloneMirExpr(boundary);
    if (increment) {
        MirExprPtr atMaximum =
            makeBinaryExpr(loc, "==", cloneMirExpr(boundary),
                           makeIntConst(loc, 2147483647));
        MirExprPtr incremented =
            makeBinaryExpr(loc, "+", std::move(result), makeIntConst(loc, 1));
        result = makeSelectExpr(loc, std::move(atMaximum),
                                makeIntConst(loc, 2147483647),
                                std::move(incremented));
    }
    return result;
}

bool matchMonotonicGuard(const MirStmt& guard, const std::string& induction,
                         MonotonicGuardClamp& clamp) {
    if (guard.kind != MirStmtKind::If || guard.elseStmt || !guard.condition ||
        guard.condition->kind != MirExprKind::Binary ||
        guard.condition->operands.size() != 2 || !guard.thenStmt) {
        return false;
    }
    const MirExpr& lhs = *guard.condition->operands[0];
    const MirExpr& rhs = *guard.condition->operands[1];
    const std::string* lhsName = scalarLoadName(&lhs);
    const std::string* rhsName = scalarLoadName(&rhs);
    const MirExpr* boundary = nullptr;
    bool increment = false;
    if (lhsName && *lhsName == induction) {
        boundary = &rhs;
        if (guard.condition->op == "<") {
            clamp.direction = GuardClampDirection::Lower;
        } else if (guard.condition->op == "<=") {
            clamp.direction = GuardClampDirection::Lower;
            increment = true;
        } else if (guard.condition->op == ">") {
            clamp.direction = GuardClampDirection::Upper;
            increment = true;
        } else if (guard.condition->op == ">=") {
            clamp.direction = GuardClampDirection::Upper;
        } else {
            return false;
        }
    } else if (rhsName && *rhsName == induction) {
        boundary = &lhs;
        if (guard.condition->op == "<") {
            clamp.direction = GuardClampDirection::Upper;
            increment = true;
        } else if (guard.condition->op == "<=") {
            clamp.direction = GuardClampDirection::Upper;
        } else if (guard.condition->op == ">") {
            clamp.direction = GuardClampDirection::Lower;
        } else if (guard.condition->op == ">=") {
            clamp.direction = GuardClampDirection::Lower;
            increment = true;
        } else {
            return false;
        }
    } else {
        return false;
    }

    std::vector<const MirStmt*> thenStatements;
    collectTransparentStatements(*guard.thenStmt, thenStatements);
    if (thenStatements.size() != 2 ||
        !matchScalarStore(thenStatements[0], induction, "+", induction, 1) ||
        thenStatements[1]->kind != MirStmtKind::Continue ||
        !boundary->type.isScalar() ||
        boundary->type.scalar != ScalarKind::Int ||
        exprHasSideEffects(*boundary) ||
        !speculatableGuardBoundary(*boundary)) {
        return false;
    }
    clamp.exclusiveBoundary =
        makeExclusiveBoundary(guard.loc, *boundary, increment);
    return true;
}

MirExprPtr* strictIncreasingLoopBound(MirStmt& loop,
                                      const std::string& induction) {
    if (!loop.condition || loop.condition->kind != MirExprKind::Binary ||
        loop.condition->operands.size() != 2) {
        return nullptr;
    }
    if (loop.condition->op == "<" &&
        isLoadOf(loop.condition->operands[0].get(), induction)) {
        return &loop.condition->operands[1];
    }
    if (loop.condition->op == ">" &&
        isLoadOf(loop.condition->operands[1].get(), induction)) {
        return &loop.condition->operands[0];
    }
    return nullptr;
}

bool loopBodyHasOtherEscapingControl(const MirStmt& body) {
    std::vector<const MirStmt*> statements;
    collectTransparentStatements(body, statements);
    if (statements.size() < 2) return true;
    for (std::size_t i = 1; i + 1 < statements.size(); ++i) {
        if (stmtHasEscapingLoopControl(*statements[i])) return true;
    }
    return false;
}

void collectReadsOutsideStmt(const MirStmt& stmt, const MirStmt* excluded,
                             std::set<std::string>& reads) {
    if (&stmt == excluded) return;
    if (stmt.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : stmt.statements) {
            collectReadsOutsideStmt(*child, excluded, reads);
        }
        return;
    }
    if (stmt.kind == MirStmtKind::If) {
        if (stmt.condition) collectExprReads(*stmt.condition, reads);
        if (stmt.thenStmt) {
            collectReadsOutsideStmt(*stmt.thenStmt, excluded, reads);
        }
        if (stmt.elseStmt) {
            collectReadsOutsideStmt(*stmt.elseStmt, excluded, reads);
        }
        return;
    }
    if (stmt.kind == MirStmtKind::While) {
        if (stmt.condition) collectExprReads(*stmt.condition, reads);
        if (stmt.body) collectReadsOutsideStmt(*stmt.body, excluded, reads);
        return;
    }
    std::set<std::string> writes;
    collectStmtReadsWrites(stmt, reads, writes);
}

bool scalarReadOutsideLoop(const MirStmt& functionBody, const MirStmt& loop,
                           const std::string& name) {
    std::set<std::string> reads;
    collectReadsOutsideStmt(functionBody, &loop, reads);
    return reads.count(name) != 0;
}

std::string freshLoopGuardName(std::set<std::string>& usedNames,
                               std::size_t& nextTemporary,
                               const std::string& role) {
    std::string name;
    do {
        name = "__loop_guard_" + role + "_" +
               std::to_string(nextTemporary++);
    } while (usedNames.count(name) != 0);
    usedNames.insert(name);
    return name;
}

bool clampMonotonicGuardsInBlock(MirStmt& block,
                                 const MirStmt& functionBody,
                                 std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary);

bool clampMonotonicGuardsInStmt(MirStmt& stmt,
                                const MirStmt& functionBody,
                                std::set<std::string>& usedNames,
                                std::size_t& nextTemporary) {
    bool changed = false;
    if (stmt.kind == MirStmtKind::Block) {
        changed |= clampMonotonicGuardsInBlock(
            stmt, functionBody, usedNames, nextTemporary);
    }
    if (stmt.thenStmt) {
        changed |= clampMonotonicGuardsInStmt(
            *stmt.thenStmt, functionBody, usedNames, nextTemporary);
    }
    if (stmt.elseStmt) {
        changed |= clampMonotonicGuardsInStmt(
            *stmt.elseStmt, functionBody, usedNames, nextTemporary);
    }
    if (stmt.body) {
        changed |= clampMonotonicGuardsInStmt(
            *stmt.body, functionBody, usedNames, nextTemporary);
    }
    return changed;
}

bool clampMonotonicGuardsInBlock(MirStmt& block,
                                 const MirStmt& functionBody,
                                 std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary) {
    bool changed = false;
    for (std::size_t i = 0; i < block.statements.size(); ++i) {
        MirStmt& loop = *block.statements[i];
        if (loop.kind == MirStmtKind::While && loop.metadata["canonical"] == "true" &&
            loop.metadata["step"] == "1" &&
            loop.metadata["bound_op"] == "<" && loop.condition &&
            loop.body) {
            std::vector<MirStmt*> bodyStatements;
            collectTransparentStatements(*loop.body, bodyStatements);
            if (bodyStatements.size() < 2) {
                changed |= clampMonotonicGuardsInStmt(
                    *block.statements[i], functionBody, usedNames, nextTemporary);
                continue;
            }
            const std::string induction = loop.metadata["induction"];
            MonotonicGuardClamp clamp;
            MirStmt& guard = *bodyStatements.front();
            MirStmt& update = *bodyStatements.back();
            MirExprPtr* originalBound =
                strictIncreasingLoopBound(loop, induction);
            if (!induction.empty() &&
                originalBound &&
                matchMonotonicGuard(guard, induction, clamp) &&
                matchScalarStore(&update, induction, "+", induction, 1) &&
                !exprHasSideEffects(**originalBound) &&
                !stmtHasCall(*loop.body) &&
                !loopBodyHasOtherEscapingControl(*loop.body)) {
                std::set<std::string> boundaryReads;
                std::set<std::string> boundReads;
                std::set<std::string> bodyReads;
                std::set<std::string> bodyWrites;
                collectExprReads(*clamp.exclusiveBoundary, boundaryReads);
                collectExprReads(**originalBound, boundReads);
                collectStmtReadsWrites(*loop.body, bodyReads, bodyWrites);
                bool invariant = true;
                for (const std::string& read : boundaryReads) {
                    invariant &= bodyWrites.count(read) == 0;
                }
                for (const std::string& read : boundReads) {
                    invariant &= bodyWrites.count(read) == 0;
                }
                if (invariant) {
                    SourceLocation loc = guard.loc;
                    MirExprPtr inductionValue =
                        makeScalarLoad(loc, induction, Type::intType());
                    MirExprPtr boundValue = cloneMirExpr(**originalBound);

                    std::size_t insertedBefore = 0;
                    if (clamp.direction == GuardClampDirection::Lower) {
                        MirExprPtr raisedCondition =
                            makeBinaryExpr(loc, "<", cloneMirExpr(*inductionValue),
                                           cloneMirExpr(*clamp.exclusiveBoundary));
                        MirExprPtr raised = makeSelectExpr(
                            loc, std::move(raisedCondition),
                            cloneMirExpr(*clamp.exclusiveBoundary),
                            cloneMirExpr(*inductionValue));
                        MirExprPtr cappedCondition =
                            makeBinaryExpr(loc, "<", cloneMirExpr(*raised),
                                           cloneMirExpr(*boundValue));
                        MirExprPtr capped = makeSelectExpr(
                            loc, std::move(cappedCondition), cloneMirExpr(*raised),
                            cloneMirExpr(*boundValue));
                        MirExprPtr enteredCondition =
                            makeBinaryExpr(loc, "<", cloneMirExpr(*inductionValue),
                                           cloneMirExpr(*boundValue));
                        MirExprPtr effectiveLower = makeSelectExpr(
                            loc, std::move(enteredCondition), std::move(capped),
                            std::move(inductionValue));

                        std::string lowerName = freshLoopGuardName(
                            usedNames, nextTemporary, "lower");
                        MirStmtPtr lower = makeInitializedScalarLocal(
                            loc, lowerName, Type::intType(), std::move(effectiveLower));
                        lower->metadata["loop_guard_clamp"] = induction;
                        lower->metadata["guard_clamp_direction"] = "lower";
                        MirStmtPtr initialize = makeScalarStore(
                            loc, induction, Type::intType(),
                            makeScalarLoad(loc, lowerName, Type::intType()));
                        initialize->metadata["loop_guard_clamp"] = induction;

                        auto position = block.statements.begin() +
                                        static_cast<std::ptrdiff_t>(i);
                        block.statements.insert(position, std::move(lower));
                        block.statements.insert(
                            block.statements.begin() +
                                static_cast<std::ptrdiff_t>(i + 1),
                            std::move(initialize));
                        insertedBefore = 2;
                        loop.metadata["lower"] = lowerName;
                        loop.metadata["guard_clamp_direction"] = "lower";
                    } else {
                        const bool restoreExit =
                            scalarReadOutsideLoop(functionBody, loop, induction);
                        MirExprPtr boundCondition =
                            makeBinaryExpr(loc, "<",
                                           cloneMirExpr(*clamp.exclusiveBoundary),
                                           cloneMirExpr(*boundValue));
                        MirExprPtr selectedBound = makeSelectExpr(
                            loc, std::move(boundCondition),
                            cloneMirExpr(*clamp.exclusiveBoundary),
                            cloneMirExpr(*boundValue));

                        std::string boundName = freshLoopGuardName(
                            usedNames, nextTemporary, "upper");
                        MirStmtPtr bound = makeInitializedScalarLocal(
                            loc, boundName, Type::intType(), std::move(selectedBound));
                        bound->metadata["loop_guard_clamp"] = induction;
                        bound->metadata["guard_clamp_direction"] = "upper";

                        block.statements.insert(
                            block.statements.begin() +
                                static_cast<std::ptrdiff_t>(i),
                            std::move(bound));
                        insertedBefore = 1;
                        if (restoreExit) {
                            MirExprPtr exitCondition =
                                makeBinaryExpr(loc, "<", cloneMirExpr(*inductionValue),
                                               cloneMirExpr(*boundValue));
                            MirExprPtr originalExit = makeSelectExpr(
                                loc, std::move(exitCondition), cloneMirExpr(*boundValue),
                                cloneMirExpr(*inductionValue));
                            std::string exitName = freshLoopGuardName(
                                usedNames, nextTemporary, "exit");
                            MirStmtPtr exit = makeInitializedScalarLocal(
                                loc, exitName, Type::intType(), std::move(originalExit));
                            exit->metadata["loop_guard_clamp"] = induction;
                            MirStmtPtr restore = makeScalarStore(
                                loc, induction, Type::intType(),
                                makeScalarLoad(loc, exitName, Type::intType()));
                            restore->metadata["loop_guard_clamp_restore"] = induction;
                            block.statements.insert(
                                block.statements.begin() +
                                    static_cast<std::ptrdiff_t>(i + 1),
                                std::move(exit));
                            insertedBefore = 2;
                            block.statements.insert(
                                block.statements.begin() +
                                    static_cast<std::ptrdiff_t>(i + insertedBefore + 1),
                                std::move(restore));
                            loop.metadata["guard_clamp_exit"] = "restored";
                        } else {
                            loop.metadata["guard_clamp_exit"] = "dead";
                        }
                        *originalBound =
                            makeScalarLoad(loc, boundName, Type::intType());
                        loop.metadata["upper"] = boundName;
                        loop.metadata["guard_clamp_direction"] = "upper";
                    }

                    loop.metadata["guard_clamped"] = "true";
                    guard = MirStmt{};
                    guard.kind = MirStmtKind::Nop;
                    guard.loc = loc;
                    i += insertedBefore;
                    changed = true;
                }
            }
        }
        changed |= clampMonotonicGuardsInStmt(
            *block.statements[i], functionBody, usedNames, nextTemporary);
    }
    return changed;
}

class LoopGuardClampPass final : public MirPass {
public:
    std::string name() const override { return "loop-guard-clamp"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            std::set<std::string> usedNames;
            std::size_t nextTemporary = 0;
            if (function.body) {
                for (const MirDecl& global : module.globals) {
                    usedNames.insert(global.name);
                }
                collectDeclaredNames(*function.body, usedNames);
                for (const ParameterInfo& parameter : function.params) {
                    usedNames.insert(parameter.name);
                }
                changed |= clampMonotonicGuardsInStmt(
                    *function.body, *function.body, usedNames, nextTemporary);
            }
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(LoopCanonPass)
MC_DEFINE_MIR_PASS_FACTORY(LoopGuardClampPass)

}  // namespace mc::mir_detail

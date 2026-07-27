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
      loop.metadata.count("step") == 0) {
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
      if (!inspectLoopExpression(
              statement->local.init ? statement->local.init->expr.get()
                                    : nullptr,
              object, induction, lower, coveredPrefix, wroteCurrent)) {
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

bool optimizeBlock(MirStmt& block) {
  bool changed = false;
  if (block.kind == MirStmtKind::Block) {
    changed |= sinkAcrossEarlyExit(block);
    for (std::size_t index = 0; index < block.statements.size(); ++index) {
      changed |= removeDeadZeroInitializer(block, index);
    }
  }
  if (block.thenStmt) changed |= optimizeBlock(*block.thenStmt);
  if (block.elseStmt) changed |= optimizeBlock(*block.elseStmt);
  if (block.body) changed |= optimizeBlock(*block.body);
  for (MirStmtPtr& child : block.statements) {
    changed |= optimizeBlock(*child);
  }
  return changed;
}

class LocalArrayInitPass final : public MirPass {
 public:
  std::string name() const override { return "local-array-init"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) changed |= optimizeBlock(*function.body);
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(LocalArrayInitPass)

}  // namespace mc::mir_detail

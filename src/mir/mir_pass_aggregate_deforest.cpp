#include "mir_pass_support.h"

#include <map>
#include <set>

namespace mc::mir_detail {
namespace {

struct AppendPattern {
  MirStmt* forward = nullptr;
  MirStmt* splice = nullptr;
  MirStmt* payload = nullptr;
  const MirExpr* root = nullptr;
  const MirExpr* fresh = nullptr;
  std::string link;
  std::string value;
};

struct FoldPattern {
  MirStmt* loop = nullptr;
  MirStmt* reduction = nullptr;
  MirStmt* advance = nullptr;
  const MirExpr* valueLoad = nullptr;
  const MirExpr* linkLoad = nullptr;
  std::string cursor;
  std::string link;
  std::string value;
};

struct SingletonPattern {
  MirStmt* linkInit = nullptr;
  MirStmt* valueInit = nullptr;
  std::string link;
  std::string value;
};

const MirExpr* indexedLoad(const MirExpr* expr, const std::string& array = {}) {
  if (!expr || expr->kind != MirExprKind::Load || !expr->address ||
      expr->address->indices.size() != 1 ||
      (!array.empty() && expr->address->name != array)) {
    return nullptr;
  }
  return expr;
}

const MirExpr* scalarStoreValue(const MirStmt* stmt, std::string& name) {
  if (!stmt || stmt->kind != MirStmtKind::Store || !stmt->address ||
      !stmt->address->indices.empty() || !stmt->expr) {
    return nullptr;
  }
  name = stmt->address->name;
  return stmt->expr.get();
}

bool sameExpr(const MirExpr& lhs, const MirExpr& rhs) {
  return sameVectorExpr(lhs, rhs);
}

void collectStraightLine(MirStmt& stmt, std::vector<MirStmt*>& result, bool& valid) {
  if (!valid) return;
  if (stmt.kind == MirStmtKind::Block) {
    for (MirStmtPtr& child : stmt.statements) collectStraightLine(*child, result, valid);
    return;
  }
  if (stmt.kind == MirStmtKind::If || stmt.kind == MirStmtKind::While ||
      stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue) {
    valid = false;
    return;
  }
  result.push_back(&stmt);
}

void collectRegions(MirStmt& stmt, std::vector<std::vector<MirStmt*>>& regions) {
  if (stmt.kind == MirStmtKind::Block) {
    std::vector<MirStmt*> current;
    auto flush = [&]() {
      if (!current.empty()) regions.push_back(std::move(current));
      current.clear();
    };
    for (MirStmtPtr& child : stmt.statements) {
      if (child->kind == MirStmtKind::If || child->kind == MirStmtKind::While ||
          child->kind == MirStmtKind::Block) {
        flush();
        collectRegions(*child, regions);
      } else {
        current.push_back(child.get());
      }
    }
    flush();
    return;
  }
  if (stmt.thenStmt) collectRegions(*stmt.thenStmt, regions);
  if (stmt.elseStmt) collectRegions(*stmt.elseStmt, regions);
  if (stmt.body) collectRegions(*stmt.body, regions);
  for (MirStmtPtr& child : stmt.statements) collectRegions(*child, regions);
}

std::vector<AppendPattern> findAppends(MirModule& module) {
  std::vector<std::vector<MirStmt*>> regions;
  for (MirFunction& function : module.functions) {
    if (function.body) collectRegions(*function.body, regions);
  }

  std::vector<AppendPattern> result;
  for (const std::vector<MirStmt*>& region : regions) {
    for (MirStmt* splice : region) {
      if (splice->kind != MirStmtKind::Store || !splice->address ||
          splice->address->indices.size() != 1 || !splice->expr ||
          exprHasSideEffects(*splice->expr) ||
          addressHasSideEffects(*splice->address)) {
        continue;
      }
      const MirExpr& root = *splice->address->indices[0];
      const MirExpr& fresh = *splice->expr;

      MirStmt* forward = nullptr;
      for (MirStmt* candidate : region) {
        if (candidate->kind != MirStmtKind::Store || !candidate->address ||
            candidate->address->name != splice->address->name ||
            candidate->address->indices.size() != 1 || !candidate->expr ||
            !sameExpr(*candidate->address->indices[0], fresh)) {
          continue;
        }
        const MirExpr* loaded = indexedLoad(candidate->expr.get(),
                                            splice->address->name);
        if (loaded && sameExpr(*loaded->address->indices[0], root)) {
          if (forward) {
            forward = nullptr;
            break;
          }
          forward = candidate;
        }
      }
      if (!forward) continue;

      for (MirStmt* payload : region) {
        if (payload->kind != MirStmtKind::Store || !payload->address ||
            payload->address->indices.size() != 1 || !payload->expr ||
            payload->address->name == splice->address->name ||
            !sameExpr(*payload->address->indices[0], fresh) ||
            addressHasSideEffects(*payload->address) ||
            exprHasSideEffects(*payload->expr)) {
          continue;
        }
        result.push_back({forward, splice, payload, &root, &fresh,
                          splice->address->name, payload->address->name});
      }
    }
  }
  return result;
}

bool matchCursorCondition(const MirExpr* condition, std::string& cursor) {
  if (!condition || condition->kind != MirExprKind::Binary ||
      condition->op != "!=" || condition->operands.size() != 2) {
    return false;
  }
  for (int side = 0; side < 2; ++side) {
    const std::string* loaded = scalarLoadName(condition->operands[side].get());
    if (loaded && isIntegerConstant(condition->operands[1 - side].get(), 0)) {
      cursor = *loaded;
      return true;
    }
  }
  return false;
}

bool matchReduction(MirStmt* stmt, const std::string& cursor,
                    std::string& value, const MirExpr*& load) {
  std::string accumulator;
  const MirExpr* rhs = scalarStoreValue(stmt, accumulator);
  if (!rhs || rhs->kind != MirExprKind::Binary || rhs->op != "+" ||
      rhs->operands.size() != 2) {
    return false;
  }
  for (int side = 0; side < 2; ++side) {
    const std::string* old = scalarLoadName(rhs->operands[side].get());
    const MirExpr* candidate = indexedLoad(rhs->operands[1 - side].get());
    if (!old || *old != accumulator || !candidate) continue;
    const std::string* index =
        scalarLoadName(candidate->address->indices[0].get());
    if (!index || *index != cursor) continue;
    value = candidate->address->name;
    load = candidate;
    return true;
  }
  return false;
}

bool matchAdvance(MirStmt* stmt, const std::string& cursor,
                  std::string& link, const MirExpr*& load) {
  std::string destination;
  const MirExpr* rhs = scalarStoreValue(stmt, destination);
  if (!rhs || destination != cursor) return false;
  const MirExpr* candidate = indexedLoad(rhs);
  if (!candidate) return false;
  const std::string* index =
      scalarLoadName(candidate->address->indices[0].get());
  if (!index || *index != cursor) return false;
  link = candidate->address->name;
  load = candidate;
  return true;
}

void collectLoops(MirStmt& stmt, std::vector<MirStmt*>& loops) {
  if (stmt.kind == MirStmtKind::While) loops.push_back(&stmt);
  if (stmt.thenStmt) collectLoops(*stmt.thenStmt, loops);
  if (stmt.elseStmt) collectLoops(*stmt.elseStmt, loops);
  if (stmt.body) collectLoops(*stmt.body, loops);
  for (MirStmtPtr& child : stmt.statements) collectLoops(*child, loops);
}

std::vector<FoldPattern> findFolds(MirModule& module) {
  std::vector<MirStmt*> loops;
  for (MirFunction& function : module.functions) {
    if (function.body) collectLoops(*function.body, loops);
  }
  std::vector<FoldPattern> result;
  for (MirStmt* loop : loops) {
    std::string cursor;
    if (!matchCursorCondition(loop->condition.get(), cursor) || !loop->body) continue;
    bool valid = true;
    std::vector<MirStmt*> body;
    collectStraightLine(*loop->body, body, valid);
    if (!valid) continue;
    MirStmt* reduction = nullptr;
    MirStmt* advance = nullptr;
    const MirExpr* valueLoad = nullptr;
    const MirExpr* linkLoad = nullptr;
    std::string value;
    std::string link;
    for (MirStmt* statement : body) {
      std::string candidateValue;
      const MirExpr* candidateValueLoad = nullptr;
      if (matchReduction(statement, cursor, candidateValue,
                         candidateValueLoad)) {
        if (reduction) {
          reduction = nullptr;
          break;
        }
        reduction = statement;
        value = std::move(candidateValue);
        valueLoad = candidateValueLoad;
        continue;
      }
      std::string candidateLink;
      const MirExpr* candidateLinkLoad = nullptr;
      if (matchAdvance(statement, cursor, candidateLink, candidateLinkLoad)) {
        if (advance) {
          advance = nullptr;
          break;
        }
        advance = statement;
        link = std::move(candidateLink);
        linkLoad = candidateLinkLoad;
        continue;
      }
      if (statement->kind != MirStmtKind::Nop) {
        reduction = nullptr;
        break;
      }
    }
    if (reduction && advance) {
      result.push_back(
          {loop, reduction, advance, valueLoad, linkLoad, cursor, link, value});
    }
  }
  return result;
}

std::vector<SingletonPattern> findSingletons(MirModule& module) {
  std::vector<std::vector<MirStmt*>> regions;
  for (MirFunction& function : module.functions) {
    if (function.body) collectRegions(*function.body, regions);
  }
  std::vector<SingletonPattern> result;
  for (const std::vector<MirStmt*>& region : regions) {
    for (MirStmt* linkInit : region) {
      if (linkInit->kind != MirStmtKind::Store || !linkInit->address ||
          linkInit->address->indices.size() != 1 ||
          !isIntegerConstant(linkInit->expr.get(), 0)) {
        continue;
      }
      for (MirStmt* valueInit : region) {
        if (valueInit->kind != MirStmtKind::Store || !valueInit->address ||
            valueInit->address->indices.size() != 1 ||
            valueInit->address->name == linkInit->address->name ||
            !sameExpr(*valueInit->address->indices[0],
                      *linkInit->address->indices[0])) {
          continue;
        }
        result.push_back({linkInit, valueInit, linkInit->address->name,
                          valueInit->address->name});
      }
    }
  }
  return result;
}

struct AccessPolicy {
  std::string link;
  std::string value;
  std::set<const MirStmt*> linkStores;
  std::set<const MirStmt*> valueStores;
  std::set<const MirExpr*> linkLoads;
  std::set<const MirExpr*> valueLoads;
};

bool validateExprAccess(const MirExpr& expr, const AccessPolicy& policy) {
  if (expr.kind == MirExprKind::Address && expr.address &&
      (expr.address->name == policy.link ||
       expr.address->name == policy.value)) {
    return false;
  }
  if (expr.kind == MirExprKind::Load && expr.address) {
    if (expr.address->name == policy.link &&
        policy.linkLoads.count(&expr) == 0) {
      return false;
    }
    if (expr.address->name == policy.value &&
        policy.valueLoads.count(&expr) == 0) {
      return false;
    }
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      if (!validateExprAccess(*index, policy)) return false;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!validateExprAccess(*operand, policy)) return false;
  }
  return true;
}

bool validateStmtAccess(const MirStmt& stmt, const AccessPolicy& policy) {
  if (stmt.kind == MirStmtKind::Store && stmt.address) {
    if (stmt.address->name == policy.link &&
        policy.linkStores.count(&stmt) == 0) {
      return false;
    }
    if (stmt.address->name == policy.value &&
        policy.valueStores.count(&stmt) == 0) {
      return false;
    }
  }
  if (stmt.local.init && stmt.local.init->expr &&
      !validateExprAccess(*stmt.local.init->expr, policy)) {
    return false;
  }
  if (stmt.expr && !validateExprAccess(*stmt.expr, policy)) return false;
  if (stmt.secondaryExpr &&
      !validateExprAccess(*stmt.secondaryExpr, policy)) {
    return false;
  }
  if (stmt.condition && !validateExprAccess(*stmt.condition, policy)) {
    return false;
  }
  if (stmt.thenStmt && !validateStmtAccess(*stmt.thenStmt, policy)) return false;
  if (stmt.elseStmt && !validateStmtAccess(*stmt.elseStmt, policy)) return false;
  if (stmt.body && !validateStmtAccess(*stmt.body, policy)) return false;
  for (const MirStmtPtr& child : stmt.statements) {
    if (!validateStmtAccess(*child, policy)) return false;
  }
  return true;
}

bool validatePolicy(const MirModule& module, const AccessPolicy& policy) {
  for (const MirDecl& global : module.globals) {
    if ((global.name == policy.link || global.name == policy.value) &&
        (!global.type.isArray() || global.type.scalar != ScalarKind::Int)) {
      return false;
    }
  }
  for (const MirFunction& function : module.functions) {
    if (function.body && !validateStmtAccess(*function.body, policy)) return false;
  }
  return true;
}

bool aggregatePair(MirModule& module, const std::string& link,
                   const std::string& value,
                   const std::vector<AppendPattern>& appends,
                   const std::vector<FoldPattern>& folds,
                   const std::vector<SingletonPattern>& singletons) {
  AccessPolicy policy;
  policy.link = link;
  policy.value = value;
  std::vector<const AppendPattern*> matchingAppends;
  for (const AppendPattern& append : appends) {
    if (append.link != link) continue;
    if (append.value != value) continue;
    matchingAppends.push_back(&append);
    policy.linkStores.insert(append.forward);
    policy.linkStores.insert(append.splice);
    policy.valueStores.insert(append.payload);
    policy.linkLoads.insert(indexedLoad(append.forward->expr.get(), link));
  }
  if (matchingAppends.empty()) return false;

  bool hasFold = false;
  for (const FoldPattern& fold : folds) {
    if (fold.link != link) continue;
    if (fold.value != value) continue;
    hasFold = true;
    policy.linkLoads.insert(fold.linkLoad);
    policy.valueLoads.insert(fold.valueLoad);
  }
  if (!hasFold) return false;

  for (const SingletonPattern& singleton : singletons) {
    if (singleton.link != link) continue;
    if (singleton.value != value) continue;
    policy.linkStores.insert(singleton.linkInit);
    policy.valueStores.insert(singleton.valueInit);
  }
  if (!validatePolicy(module, policy)) return false;

  for (const AppendPattern* append : matchingAppends) {
    SourceLocation loc = append->payload->loc;
    MirExprPtr inserted = std::move(append->payload->expr);
    append->payload->address->indices[0] = cloneMirExpr(*append->root);
    auto oldValue = std::make_unique<MirExpr>();
    oldValue->kind = MirExprKind::Load;
    oldValue->loc = loc;
    oldValue->type = Type::intType();
    oldValue->address = cloneMirAddress(*append->payload->address);
    append->payload->expr =
        makeBinaryExpr(loc, "+", std::move(oldValue), std::move(inserted));
    append->payload->metadata["append_only_aggregate"] =
        "wrapping-add-representative";

    append->splice->kind = MirStmtKind::Nop;
    append->splice->address.reset();
    append->splice->expr.reset();
    append->splice->metadata["append_only_aggregate"] = "elided-link-splice";
  }
  for (MirFunction& function : module.functions) {
    if (!function.body) continue;
    bool touches = false;
    std::set<std::string> reads;
    std::set<std::string> writes;
    collectStmtReadsWrites(*function.body, reads, writes);
    touches = reads.count(link) || reads.count(value) || writes.count(link) ||
              writes.count(value);
    if (touches) {
      function.metadata["append_only_aggregate"] =
          "closed-world-wrapping-add-fold";
    }
  }
  return true;
}

class AppendOnlyAggregatePass final : public MirPass {
 public:
  std::string name() const override { return "append-only-aggregate"; }

  bool run(MirModule& module) override {
    std::vector<AppendPattern> appends = findAppends(module);
    std::vector<FoldPattern> folds = findFolds(module);
    std::vector<SingletonPattern> singletons = findSingletons(module);
    std::set<std::pair<std::string, std::string>> pairs;
    for (const AppendPattern& append : appends) {
      pairs.insert({append.link, append.value});
    }
    bool changed = false;
    for (const auto& pair : pairs) {
      changed |= aggregatePair(module, pair.first, pair.second, appends, folds,
                               singletons);
    }
    return changed;
  }
};

}  // namespace

std::unique_ptr<MirPass> createAppendOnlyAggregatePass() {
  return std::make_unique<AppendOnlyAggregatePass>();
}

}  // namespace mc::mir_detail

#include "mir_pass_support.h"

#include <map>
#include <set>

namespace mc::mir_detail {
namespace {

struct AppendPattern {
  MirFunction* function = nullptr;
  MirStmt* forward = nullptr;
  MirStmt* splice = nullptr;
  MirStmt* payload = nullptr;
  const MirExpr* root = nullptr;
  const MirExpr* fresh = nullptr;
  std::string link;
  std::string value;
  std::set<std::string> stableNames;
};

bool functionShadowsObject(const MirFunction& function,
                           const std::string& name) {
  for (const ParameterInfo& parameter : function.params) {
    if (parameter.name == name) return true;
  }
  std::set<std::string> locals;
  if (function.body) collectDeclaredNames(*function.body, locals);
  return locals.count(name) != 0;
}

void collectScalarDefinitions(const MirStmt& stmt, const std::string& name,
                              std::vector<const MirExpr*>& definitions,
                              bool& invalid) {
  if (stmt.kind == MirStmtKind::Local && stmt.local.name == name) {
    if (!stmt.local.init || stmt.local.init->kind != MirInitKind::Expr ||
        !stmt.local.init->expr) {
      invalid = true;
    } else {
      definitions.push_back(stmt.local.init->expr.get());
    }
  }
  if (stmt.kind == MirStmtKind::Store &&
      isScalarAddressOf(stmt.address.get(), name)) {
    if (!stmt.expr) {
      invalid = true;
    } else {
      definitions.push_back(stmt.expr.get());
    }
  }
  if (stmt.thenStmt) {
    collectScalarDefinitions(*stmt.thenStmt, name, definitions, invalid);
  }
  if (stmt.elseStmt) {
    collectScalarDefinitions(*stmt.elseStmt, name, definitions, invalid);
  }
  if (stmt.body) {
    collectScalarDefinitions(*stmt.body, name, definitions, invalid);
  }
  for (const MirStmtPtr& child : stmt.statements) {
    collectScalarDefinitions(*child, name, definitions, invalid);
  }
}

bool proveRepresentativeCursor(const MirFunction& function,
                               const std::string& cursor,
                               const std::string& aggregateLink,
                               const std::string& aggregateValue) {
  if (!function.body) return false;
  for (const ParameterInfo& parameter : function.params) {
    if (parameter.name == cursor) return false;
  }
  std::set<std::string> locals;
  collectDeclaredNames(*function.body, locals);
  if (locals.count(cursor) == 0) return false;

  std::vector<const MirExpr*> definitions;
  bool invalid = false;
  collectScalarDefinitions(*function.body, cursor, definitions, invalid);
  if (invalid || definitions.empty()) return false;
  for (const MirExpr* definition : definitions) {
    if (!definition || definition->kind != MirExprKind::Load ||
        !definition->address || definition->address->indices.size() != 1 ||
        definition->address->name == aggregateLink ||
        definition->address->name == aggregateValue) {
      return false;
    }
  }
  return true;
}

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
  std::map<const MirStmt*, MirFunction*> owners;
  for (MirFunction& function : module.functions) {
    if (!function.body) continue;
    const std::size_t first = regions.size();
    collectRegions(*function.body, regions);
    for (std::size_t index = first; index < regions.size(); ++index) {
      for (const MirStmt* statement : regions[index]) {
        owners[statement] = &function;
      }
    }
  }

  std::vector<AppendPattern> result;
  for (const std::vector<MirStmt*>& region : regions) {
    if (region.empty()) continue;
    MirFunction* owner = owners[region.front()];
    if (!owner) continue;
    for (std::size_t spliceIndex = 0; spliceIndex < region.size();
         ++spliceIndex) {
      MirStmt* splice = region[spliceIndex];
      if (splice->kind != MirStmtKind::Store || !splice->address ||
          splice->address->indices.size() != 1 || !splice->expr ||
          exprHasSideEffects(*splice->expr) ||
          addressHasSideEffects(*splice->address)) {
        continue;
      }
      const MirExpr& root = *splice->address->indices[0];
      const MirExpr& fresh = *splice->expr;

      MirStmt* forward = nullptr;
      std::size_t forwardIndex = 0;
      bool ambiguousForward = false;
      for (std::size_t candidateIndex = 0; candidateIndex < spliceIndex;
           ++candidateIndex) {
        MirStmt* candidate = region[candidateIndex];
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
            ambiguousForward = true;
            break;
          }
          forward = candidate;
          forwardIndex = candidateIndex;
        }
      }
      if (!forward || ambiguousForward) continue;

      MirStmt* payload = nullptr;
      std::size_t payloadIndex = 0;
      bool ambiguousPayload = false;
      for (std::size_t candidateIndex = spliceIndex + 1;
           candidateIndex < region.size(); ++candidateIndex) {
        MirStmt* candidate = region[candidateIndex];
        MirStmt* payloadCandidate = candidate;
        if (payloadCandidate->kind != MirStmtKind::Store ||
            !payloadCandidate->address ||
            payloadCandidate->address->indices.size() != 1 ||
            !payloadCandidate->expr ||
            payloadCandidate->address->name == splice->address->name ||
            !sameExpr(*payloadCandidate->address->indices[0], fresh) ||
            addressHasSideEffects(*payloadCandidate->address) ||
            exprHasSideEffects(*payloadCandidate->expr)) {
          continue;
        }
        if (payload) {
          ambiguousPayload = true;
          break;
        }
        payload = payloadCandidate;
        payloadIndex = candidateIndex;
      }
      if (!payload || ambiguousPayload) continue;

      std::set<std::string> stableNames;
      collectExprReads(root, stableNames);
      collectExprReads(fresh, stableNames);
      collectExprReads(*payload->expr, stableNames);
      bool stable = true;
      for (std::size_t index = forwardIndex + 1; index < payloadIndex; ++index) {
        MirStmt* statement = region[index];
        if (statement == splice) continue;
        if (stmtHasCall(*statement) || statement->kind == MirStmtKind::Return) {
          stable = false;
          break;
        }
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*statement, reads, writes);
        for (const std::string& name : stableNames) {
          if (writes.count(name) != 0) {
            stable = false;
            break;
          }
        }
        if (!stable) break;
      }
      if (!stable) continue;

      const std::string* rootCursor = scalarLoadName(&root);
      const std::string* freshScalar = scalarLoadName(&fresh);
      if (!rootCursor || !freshScalar || *rootCursor == *freshScalar ||
          !proveRepresentativeCursor(*owner, *rootCursor,
                                     splice->address->name,
                                     payload->address->name)) {
        continue;
      }

      bool terminating = false;
      for (std::size_t index = payloadIndex + 1; index < region.size(); ++index) {
        const MirStmt* tail = region[index];
        if (tail->kind == MirStmtKind::Nop) continue;
        if (tail->kind != MirStmtKind::Return || terminating ||
            (tail->expr && exprReadsName(tail->expr.get(), *freshScalar))) {
          terminating = false;
          break;
        }
        terminating = true;
        for (std::size_t rest = index + 1; rest < region.size(); ++rest) {
          if (region[rest]->kind != MirStmtKind::Nop) terminating = false;
        }
        break;
      }
      if (!terminating) continue;

      bool freshEscapesOwner = false;
      bool freshIsGlobal = false;
      for (const MirDecl& global : module.globals) {
        freshIsGlobal |= global.name == *freshScalar;
      }
      if (freshIsGlobal) {
        for (const MirFunction& other : module.functions) {
          if (&other == owner || !other.body) continue;
          std::set<std::string> reads;
          std::set<std::string> writes;
          collectStmtReadsWrites(*other.body, reads, writes);
          if (reads.count(*freshScalar) != 0) {
            freshEscapesOwner = true;
            break;
          }
        }
      }
      if (freshEscapesOwner) continue;
      result.push_back({owner, forward, splice, payload, &root, &fresh,
                        splice->address->name, payload->address->name,
                        std::move(stableNames)});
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

bool validateInitAccess(const MirInit& init, const AccessPolicy& policy) {
  if (init.expr && !validateExprAccess(*init.expr, policy)) return false;
  for (const MirInitPtr& child : init.children) {
    if (!validateInitAccess(*child, policy)) return false;
  }
  return true;
}

bool validateAddressIndices(const MirAddress* address,
                            const AccessPolicy& policy) {
  if (!address) return true;
  for (const MirExprPtr& index : address->indices) {
    if (!validateExprAccess(*index, policy)) return false;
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
  if (stmt.local.init && !validateInitAccess(*stmt.local.init, policy)) {
    return false;
  }
  if (!validateAddressIndices(stmt.address.get(), policy) ||
      !validateAddressIndices(stmt.sourceAddress.get(), policy) ||
      !validateAddressIndices(stmt.coefficientAddress.get(), policy)) {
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
  for (const MirExprPtr& operand : stmt.operands) {
    if (!validateExprAccess(*operand, policy)) return false;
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
  if (policy.link == policy.value) return false;
  const MirDecl* linkDecl = nullptr;
  const MirDecl* valueDecl = nullptr;
  for (const MirDecl& global : module.globals) {
    if (global.name == policy.link) linkDecl = &global;
    if (global.name == policy.value) valueDecl = &global;
  }
  if (!linkDecl || !valueDecl || linkDecl->isConst || valueDecl->isConst ||
      linkDecl->type.scalar != ScalarKind::Int ||
      valueDecl->type.scalar != ScalarKind::Int ||
      linkDecl->type.dims.size() != 1 || valueDecl->type.dims.size() != 1 ||
      linkDecl->type.dims != valueDecl->type.dims) {
    return false;
  }
  for (const MirFunction& function : module.functions) {
    if (functionShadowsObject(function, policy.link) ||
        functionShadowsObject(function, policy.value)) {
      return false;
    }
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
    MirExprPtr root = cloneMirExpr(*append->root);
    MirExprPtr fresh = cloneMirExpr(*append->fresh);
    MirStmtPtr originalSplice = cloneMirStmt(*append->splice);
    MirStmtPtr originalPayload = cloneMirStmt(*append->payload);
    MirStmtPtr aggregatedPayload = cloneMirStmt(*append->payload);
    MirExprPtr inserted = std::move(aggregatedPayload->expr);
    aggregatedPayload->address->indices[0] = cloneMirExpr(*root);
    auto oldValue = std::make_unique<MirExpr>();
    oldValue->kind = MirExprKind::Load;
    oldValue->loc = loc;
    oldValue->type = Type::intType();
    oldValue->address = cloneMirAddress(*aggregatedPayload->address);
    aggregatedPayload->expr =
        makeBinaryExpr(loc, "+", std::move(oldValue), std::move(inserted));
    aggregatedPayload->metadata["representative_aggregate_forwarding"] =
        "wrapping-add";

    append->splice->kind = MirStmtKind::If;
    append->splice->condition =
        makeBinaryExpr(loc, "==", cloneMirExpr(*root), cloneMirExpr(*fresh));
    append->splice->thenStmt = std::move(originalSplice);
    append->splice->elseStmt.reset();
    append->splice->address.reset();
    append->splice->expr.reset();
    append->splice->metadata["representative_aggregate_forwarding"] =
        "must-alias-fallback";

    append->payload->kind = MirStmtKind::If;
    append->payload->condition =
        makeBinaryExpr(loc, "!=", std::move(root), std::move(fresh));
    append->payload->thenStmt = std::move(aggregatedPayload);
    append->payload->elseStmt = std::move(originalPayload);
    append->payload->address.reset();
    append->payload->expr.reset();
    append->payload->metadata["representative_aggregate_forwarding"] =
        "runtime-distinct-node";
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
      function.metadata["representative_aggregate_forwarding"] =
          "closed-object-use-wrapping-add";
    }
  }
  return true;
}

class RepresentativeAggregateForwardingPass final : public MirPass {
 public:
  std::string name() const override {
    return "representative-aggregate-forwarding";
  }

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

MC_DEFINE_MIR_PASS_FACTORY(RepresentativeAggregateForwardingPass)

}  // namespace mc::mir_detail

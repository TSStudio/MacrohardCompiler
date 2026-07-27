#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

struct HashForm {
  MirFunction* function = nullptr;
  MirExpr* returned = nullptr;
  std::string keyParameter;
  std::size_t keyParameterIndex = 0;
  std::string modulus;
};

struct HashClient {
  MirFunction* function = nullptr;
  std::string keyParameter;
  std::string hashLocal;
  std::set<std::string> indexedArrays;
};

void collectReturns(MirStmt& stmt, std::vector<MirStmt*>& returns) {
  if (stmt.kind == MirStmtKind::Return) returns.push_back(&stmt);
  if (stmt.thenStmt) collectReturns(*stmt.thenStmt, returns);
  if (stmt.elseStmt) collectReturns(*stmt.elseStmt, returns);
  if (stmt.body) collectReturns(*stmt.body, returns);
  for (MirStmtPtr& child : stmt.statements) collectReturns(*child, returns);
}

void collectLocalNames(const MirStmt& stmt, std::set<std::string>& locals) {
  if (stmt.kind == MirStmtKind::Local) locals.insert(stmt.local.name);
  if (stmt.thenStmt) collectLocalNames(*stmt.thenStmt, locals);
  if (stmt.elseStmt) collectLocalNames(*stmt.elseStmt, locals);
  if (stmt.body) collectLocalNames(*stmt.body, locals);
  for (const MirStmtPtr& child : stmt.statements) {
    collectLocalNames(*child, locals);
  }
}

bool matchHashForm(MirFunction& function, HashForm& form) {
  if (!function.body || function.params.empty() ||
      function.returnType.scalar != ScalarKind::Int ||
      !function.returnType.isScalar() || stmtHasCall(*function.body)) {
    return false;
  }
  std::vector<MirStmt*> returns;
  collectReturns(*function.body, returns);
  if (returns.size() != 1 || !returns[0]->expr ||
      returns[0]->expr->kind != MirExprKind::Binary ||
      returns[0]->expr->op != "%" || returns[0]->expr->operands.size() != 2) {
    return false;
  }
  const std::string* key =
      scalarLoadName(returns[0]->expr->operands[0].get());
  const std::string* modulus =
      scalarLoadName(returns[0]->expr->operands[1].get());
  if (!key || !modulus) return false;
  auto parameter = std::find_if(
      function.params.begin(), function.params.end(),
      [&](const ParameterInfo& item) {
        return item.name == *key && item.type.isScalar() &&
               item.type.scalar == ScalarKind::Int;
      });
  if (parameter == function.params.end()) return false;

  std::set<std::string> reads;
  std::set<std::string> writes;
  std::set<std::string> locals;
  collectStmtReadsWrites(*function.body, reads, writes);
  collectLocalNames(*function.body, locals);
  for (const std::string& write : writes) {
    if (locals.find(write) == locals.end()) return false;
  }
  for (const ParameterInfo& item : function.params) {
    if (item.name != *key && reads.find(item.name) != reads.end()) return false;
  }

  form = {&function, returns[0]->expr.get(), *key,
          static_cast<std::size_t>(parameter - function.params.begin()),
          *modulus};
  return true;
}

void collectCallsExpr(const MirExpr& expr, const std::string& callee,
                      std::size_t& calls) {
  if (expr.kind == MirExprKind::Call && expr.callee == callee) ++calls;
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      collectCallsExpr(*index, callee, calls);
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    collectCallsExpr(*operand, callee, calls);
  }
}

void collectCallsStmt(const MirStmt& stmt, const std::string& callee,
                      std::size_t& calls) {
  if (stmt.local.init && stmt.local.init->expr) {
    collectCallsExpr(*stmt.local.init->expr, callee, calls);
  }
  if (stmt.address) {
    for (const MirExprPtr& index : stmt.address->indices) {
      collectCallsExpr(*index, callee, calls);
    }
  }
  if (stmt.expr) collectCallsExpr(*stmt.expr, callee, calls);
  if (stmt.condition) collectCallsExpr(*stmt.condition, callee, calls);
  if (stmt.thenStmt) collectCallsStmt(*stmt.thenStmt, callee, calls);
  if (stmt.elseStmt) collectCallsStmt(*stmt.elseStmt, callee, calls);
  if (stmt.body) collectCallsStmt(*stmt.body, callee, calls);
  for (const MirStmtPtr& child : stmt.statements) {
    collectCallsStmt(*child, callee, calls);
  }
}

void findDirectHashLocals(MirStmt& stmt, const HashForm& hash,
                          const MirFunction& client,
                          std::vector<HashClient>& clients) {
  if (stmt.kind == MirStmtKind::Local && stmt.local.init &&
      stmt.local.init->expr &&
      stmt.local.init->expr->kind == MirExprKind::Call &&
      stmt.local.init->expr->callee == hash.function->name &&
      stmt.local.init->expr->operands.size() ==
          hash.function->params.size()) {
    const std::string* argument =
        scalarLoadName(
            stmt.local.init->expr->operands[hash.keyParameterIndex].get());
    if (argument) {
      auto parameter = std::find_if(
          client.params.begin(), client.params.end(),
          [&](const ParameterInfo& item) { return item.name == *argument; });
      if (parameter != client.params.end() && parameter->type.isScalar() &&
          parameter->type.scalar == ScalarKind::Int) {
        clients.push_back(
            {const_cast<MirFunction*>(&client), *argument, stmt.local.name, {}});
      }
    }
  }
  if (stmt.thenStmt) findDirectHashLocals(*stmt.thenStmt, hash, client, clients);
  if (stmt.elseStmt) findDirectHashLocals(*stmt.elseStmt, hash, client, clients);
  if (stmt.body) findDirectHashLocals(*stmt.body, hash, client, clients);
  for (MirStmtPtr& child : stmt.statements) {
    findDirectHashLocals(*child, hash, client, clients);
  }
}

void collectStoresToName(MirStmt& stmt, const std::string& name,
                         std::vector<MirStmt*>& stores) {
  if (stmt.kind == MirStmtKind::Store && stmt.address &&
      stmt.address->name == name) {
    stores.push_back(&stmt);
  }
  if (stmt.thenStmt) collectStoresToName(*stmt.thenStmt, name, stores);
  if (stmt.elseStmt) collectStoresToName(*stmt.elseStmt, name, stores);
  if (stmt.body) collectStoresToName(*stmt.body, name, stores);
  for (MirStmtPtr& child : stmt.statements) {
    collectStoresToName(*child, name, stores);
  }
}

bool stmtCallsAnyClient(const MirStmt& stmt,
                        const std::set<std::string>& clients) {
  for (const std::string& client : clients) {
    std::size_t calls = 0;
    collectCallsStmt(stmt, client, calls);
    if (calls != 0) return true;
  }
  return false;
}

bool modulusIsStable(MirModule& module, const HashForm& hash,
                     const std::vector<HashClient>& clients) {
  const MirDecl* declaration = nullptr;
  for (const MirDecl& global : module.globals) {
    if (global.name == hash.modulus) declaration = &global;
  }
  if (!declaration || !declaration->type.isScalar() ||
      declaration->type.scalar != ScalarKind::Int) {
    return false;
  }
  if (declaration->isConst) return true;

  std::set<std::string> clientNames;
  for (const HashClient& client : clients) {
    clientNames.insert(client.function->name);
  }
  MirFunction* owner = nullptr;
  MirStmt* uniqueStore = nullptr;
  for (MirFunction& function : module.functions) {
    if (!function.body) continue;
    std::vector<MirStmt*> stores;
    collectStoresToName(*function.body, hash.modulus, stores);
    if (!stores.empty()) {
      if (stores.size() != 1 || uniqueStore) return false;
      owner = &function;
      uniqueStore = stores.front();
    }
  }
  if (!owner || !owner->body || owner->body->kind != MirStmtKind::Block ||
      owner == hash.function ||
      clientNames.find(owner->name) != clientNames.end()) {
    return false;
  }

  std::size_t storeIndex = owner->body->statements.size();
  for (std::size_t i = 0; i < owner->body->statements.size(); ++i) {
    if (owner->body->statements[i].get() == uniqueStore) storeIndex = i;
  }
  if (storeIndex == owner->body->statements.size()) return false;

  for (const MirFunction& function : module.functions) {
    if (!function.body) continue;
    if (&function != owner &&
        stmtCallsAnyClient(*function.body, clientNames)) {
      return false;
    }
  }
  for (std::size_t i = 0; i <= storeIndex; ++i) {
    if (stmtCallsAnyClient(*owner->body->statements[i], clientNames)) {
      return false;
    }
  }
  return true;
}

bool addressUsesHash(const MirAddress& address, const std::string& hashLocal) {
  if (address.indices.size() != 1) return false;
  const std::string* loaded = scalarLoadName(address.indices[0].get());
  return loaded && *loaded == hashLocal;
}

void collectHashIndexedExpr(const MirExpr& expr, HashClient& client) {
  if (expr.address && addressUsesHash(*expr.address, client.hashLocal)) {
    client.indexedArrays.insert(expr.address->name);
  }
  if (expr.address) {
    for (const MirExprPtr& index : expr.address->indices) {
      collectHashIndexedExpr(*index, client);
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    collectHashIndexedExpr(*operand, client);
  }
}

void collectHashIndexedStmt(const MirStmt& stmt, HashClient& client) {
  if (stmt.address && addressUsesHash(*stmt.address, client.hashLocal)) {
    client.indexedArrays.insert(stmt.address->name);
  }
  if (stmt.local.init && stmt.local.init->expr) {
    collectHashIndexedExpr(*stmt.local.init->expr, client);
  }
  if (stmt.expr) collectHashIndexedExpr(*stmt.expr, client);
  if (stmt.condition) collectHashIndexedExpr(*stmt.condition, client);
  if (stmt.thenStmt) collectHashIndexedStmt(*stmt.thenStmt, client);
  if (stmt.elseStmt) collectHashIndexedStmt(*stmt.elseStmt, client);
  if (stmt.body) collectHashIndexedStmt(*stmt.body, client);
  for (const MirStmtPtr& child : stmt.statements) {
    collectHashIndexedStmt(*child, client);
  }
}

bool hashLocalUseIsBucketIndexExpr(const MirExpr& expr,
                                   const std::string& hashLocal,
                                   const std::string& bucket,
                                   bool insideBucketIndex = false) {
  const std::string* loaded = scalarLoadName(&expr);
  if (loaded && *loaded == hashLocal && !insideBucketIndex) return false;
  if (expr.address) {
    bool bucketAddress = expr.address->name == bucket &&
                         expr.address->indices.size() == 1;
    for (const MirExprPtr& index : expr.address->indices) {
      if (!hashLocalUseIsBucketIndexExpr(*index, hashLocal, bucket,
                                         bucketAddress)) {
        return false;
      }
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!hashLocalUseIsBucketIndexExpr(*operand, hashLocal, bucket,
                                       insideBucketIndex)) {
      return false;
    }
  }
  return true;
}

bool hashLocalUseIsBucketIndexStmt(const MirStmt& stmt,
                                   const std::string& hashLocal,
                                   const std::string& bucket) {
  if (stmt.address) {
    bool bucketAddress =
        stmt.address->name == bucket && stmt.address->indices.size() == 1;
    for (const MirExprPtr& index : stmt.address->indices) {
      if (!hashLocalUseIsBucketIndexExpr(*index, hashLocal, bucket,
                                         bucketAddress)) {
        return false;
      }
    }
  }
  if (stmt.local.init && stmt.local.init->expr &&
      !hashLocalUseIsBucketIndexExpr(*stmt.local.init->expr, hashLocal, bucket)) {
    return false;
  }
  if (stmt.expr &&
      !hashLocalUseIsBucketIndexExpr(*stmt.expr, hashLocal, bucket)) {
    return false;
  }
  if (stmt.condition &&
      !hashLocalUseIsBucketIndexExpr(*stmt.condition, hashLocal, bucket)) {
    return false;
  }
  if (stmt.thenStmt &&
      !hashLocalUseIsBucketIndexStmt(*stmt.thenStmt, hashLocal, bucket)) {
    return false;
  }
  if (stmt.elseStmt &&
      !hashLocalUseIsBucketIndexStmt(*stmt.elseStmt, hashLocal, bucket)) {
    return false;
  }
  if (stmt.body &&
      !hashLocalUseIsBucketIndexStmt(*stmt.body, hashLocal, bucket)) {
    return false;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!hashLocalUseIsBucketIndexStmt(*child, hashLocal, bucket)) return false;
  }
  return true;
}

bool bucketAccessUsesHashExpr(const MirExpr& expr, const std::string& bucket,
                              const std::string& hashLocal) {
  if (expr.address) {
    if (expr.address->name == bucket &&
        !addressUsesHash(*expr.address, hashLocal)) {
      return false;
    }
    for (const MirExprPtr& index : expr.address->indices) {
      if (!bucketAccessUsesHashExpr(*index, bucket, hashLocal)) return false;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (!bucketAccessUsesHashExpr(*operand, bucket, hashLocal)) return false;
  }
  return true;
}

bool bucketAccessUsesHashInit(const MirInit& init, const std::string& bucket,
                              const std::string& hashLocal) {
  if (init.expr &&
      !bucketAccessUsesHashExpr(*init.expr, bucket, hashLocal)) {
    return false;
  }
  for (const MirInitPtr& child : init.children) {
    if (!bucketAccessUsesHashInit(*child, bucket, hashLocal)) return false;
  }
  return true;
}

bool bucketAccessUsesHashAddress(const MirAddress* address,
                                 const std::string& bucket,
                                 const std::string& hashLocal) {
  if (!address) return true;
  if (address->name == bucket && !addressUsesHash(*address, hashLocal)) {
    return false;
  }
  for (const MirExprPtr& index : address->indices) {
    if (!bucketAccessUsesHashExpr(*index, bucket, hashLocal)) return false;
  }
  return true;
}

bool bucketAccessUsesHashStmt(const MirStmt& stmt, const std::string& bucket,
                              const std::string& hashLocal) {
  if (!bucketAccessUsesHashAddress(stmt.address.get(), bucket, hashLocal) ||
      !bucketAccessUsesHashAddress(stmt.sourceAddress.get(), bucket,
                                   hashLocal) ||
      !bucketAccessUsesHashAddress(stmt.coefficientAddress.get(), bucket,
                                   hashLocal)) {
    return false;
  }
  if (stmt.local.init &&
      !bucketAccessUsesHashInit(*stmt.local.init, bucket, hashLocal)) {
    return false;
  }
  for (const MirExpr* expr :
       {stmt.expr.get(), stmt.secondaryExpr.get(), stmt.condition.get()}) {
    if (expr && !bucketAccessUsesHashExpr(*expr, bucket, hashLocal)) {
      return false;
    }
  }
  for (const MirExprPtr& operand : stmt.operands) {
    if (!bucketAccessUsesHashExpr(*operand, bucket, hashLocal)) return false;
  }
  for (const MirStmt* child :
       {stmt.thenStmt.get(), stmt.elseStmt.get(), stmt.body.get()}) {
    if (child && !bucketAccessUsesHashStmt(*child, bucket, hashLocal)) {
      return false;
    }
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (!bucketAccessUsesHashStmt(*child, bucket, hashLocal)) return false;
  }
  return true;
}

bool exprComparesKeyAtCursor(const MirExpr& expr,
                             const std::string& keyParameter,
                             std::string& keyArray,
                             std::string& cursor) {
  if (expr.kind == MirExprKind::Binary && expr.op == "==" &&
      expr.operands.size() == 2) {
    for (int side = 0; side < 2; ++side) {
      const std::string* key =
          scalarLoadName(expr.operands[side].get());
      const MirExpr* load = expr.operands[1 - side].get();
      if (!key || *key != keyParameter || load->kind != MirExprKind::Load ||
          !load->address || load->address->indices.size() != 1) {
        continue;
      }
      const std::string* index =
          scalarLoadName(load->address->indices[0].get());
      if (!index) continue;
      keyArray = load->address->name;
      cursor = *index;
      return true;
    }
  }
  for (const MirExprPtr& operand : expr.operands) {
    if (exprComparesKeyAtCursor(*operand, keyParameter, keyArray, cursor)) {
      return true;
    }
  }
  return false;
}

bool findKeyComparison(const MirStmt& stmt, const std::string& keyParameter,
                       std::string& keyArray, std::string& cursor) {
  if (stmt.condition &&
      exprComparesKeyAtCursor(*stmt.condition, keyParameter, keyArray, cursor)) {
    return true;
  }
  if (stmt.thenStmt &&
      findKeyComparison(*stmt.thenStmt, keyParameter, keyArray, cursor)) {
    return true;
  }
  if (stmt.elseStmt &&
      findKeyComparison(*stmt.elseStmt, keyParameter, keyArray, cursor)) {
    return true;
  }
  if (stmt.body &&
      findKeyComparison(*stmt.body, keyParameter, keyArray, cursor)) {
    return true;
  }
  for (const MirStmtPtr& child : stmt.statements) {
    if (findKeyComparison(*child, keyParameter, keyArray, cursor)) return true;
  }
  return false;
}

bool findCursorAdvance(const MirStmt& stmt, const std::string& cursor,
                       std::string& linkArray) {
  if (stmt.kind == MirStmtKind::Store && stmt.address &&
      stmt.address->indices.empty() && stmt.address->name == cursor &&
      stmt.expr && stmt.expr->kind == MirExprKind::Load &&
      stmt.expr->address && stmt.expr->address->indices.size() == 1) {
    const std::string* index =
        scalarLoadName(stmt.expr->address->indices[0].get());
    if (index && *index == cursor) {
      linkArray = stmt.expr->address->name;
      return true;
    }
  }
  if (stmt.thenStmt && findCursorAdvance(*stmt.thenStmt, cursor, linkArray)) {
    return true;
  }
  if (stmt.elseStmt && findCursorAdvance(*stmt.elseStmt, cursor, linkArray)) {
    return true;
  }
  if (stmt.body && findCursorAdvance(*stmt.body, cursor, linkArray)) return true;
  for (const MirStmtPtr& child : stmt.statements) {
    if (findCursorAdvance(*child, cursor, linkArray)) return true;
  }
  return false;
}

bool bucketHasPrepend(const MirStmt& stmt, const std::string& bucket,
                      const std::string& hashLocal,
                      const std::string& linkArray) {
  std::vector<const MirStmt*> bucketStores;
  std::vector<const MirStmt*> linkStores;
  std::function<void(const MirStmt&)> collect = [&](const MirStmt& node) {
    if (node.kind == MirStmtKind::Store && node.address && node.expr) {
      if (node.address->name == bucket &&
          addressUsesHash(*node.address, hashLocal)) {
        bucketStores.push_back(&node);
      }
      if (node.address->name == linkArray &&
          node.address->indices.size() == 1 &&
          node.expr->kind == MirExprKind::Load && node.expr->address &&
          node.expr->address->name == bucket &&
          addressUsesHash(*node.expr->address, hashLocal)) {
        linkStores.push_back(&node);
      }
    }
    if (node.thenStmt) collect(*node.thenStmt);
    if (node.elseStmt) collect(*node.elseStmt);
    if (node.body) collect(*node.body);
    for (const MirStmtPtr& child : node.statements) collect(*child);
  };
  collect(stmt);
  for (const MirStmt* bucketStore : bucketStores) {
    for (const MirStmt* linkStore : linkStores) {
      if (sameVectorExpr(*bucketStore->expr,
                         *linkStore->address->indices[0])) {
        return true;
      }
    }
  }
  return false;
}

std::int64_t powerOfTwoBucketCount(std::int64_t capacity) {
  std::int64_t result = 1;
  while (result <= capacity / 2) result *= 2;
  return result;
}

bool widenHash(MirModule& module, HashForm& hash) {
  std::vector<HashClient> clients;
  std::size_t allCalls = 0;
  for (MirFunction& function : module.functions) {
    if (!function.body || &function == hash.function) continue;
    std::size_t calls = 0;
    collectCallsStmt(*function.body, hash.function->name, calls);
    allCalls += calls;
    if (calls != 0) {
      std::size_t before = clients.size();
      findDirectHashLocals(*function.body, hash, function, clients);
      if (clients.size() - before != calls) return false;
    }
  }
  if (allCalls < 2 || clients.size() < 2) return false;
  if (!modulusIsStable(module, hash, clients)) return false;
  for (HashClient& client : clients) {
    collectHashIndexedStmt(*client.function->body, client);
  }

  std::set<std::string> common = clients.front().indexedArrays;
  for (const HashClient& client : clients) {
    std::set<std::string> intersection;
    std::set_intersection(common.begin(), common.end(),
                          client.indexedArrays.begin(),
                          client.indexedArrays.end(),
                          std::inserter(intersection, intersection.begin()));
    common = std::move(intersection);
  }

  for (const std::string& bucket : common) {
    const MirDecl* bucketDecl = nullptr;
    for (const MirDecl& global : module.globals) {
      if (global.name == bucket) bucketDecl = &global;
    }
    if (!bucketDecl || bucketDecl->type.scalar != ScalarKind::Int ||
        bucketDecl->type.dims.size() != 1 || bucketDecl->type.dims[0] < 1024 ||
        bucketDecl->init) {
      continue;
    }

    bool valid = true;
    std::string keyArray;
    std::string linkArray;
    bool hasPrepend = false;
    for (HashClient& client : clients) {
      if (!hashLocalUseIsBucketIndexStmt(*client.function->body,
                                         client.hashLocal, bucket) ||
          !bucketAccessUsesHashStmt(*client.function->body, bucket,
                                    client.hashLocal)) {
        valid = false;
        break;
      }
      std::string clientKey;
      std::string cursor;
      std::string clientLink;
      if (!findKeyComparison(*client.function->body, client.keyParameter,
                             clientKey, cursor) ||
          !findCursorAdvance(*client.function->body, cursor, clientLink)) {
        valid = false;
        break;
      }
      if ((!keyArray.empty() && keyArray != clientKey) ||
          (!linkArray.empty() && linkArray != clientLink)) {
        valid = false;
        break;
      }
      keyArray = clientKey;
      linkArray = clientLink;
      hasPrepend |= bucketHasPrepend(*client.function->body, bucket,
                                     client.hashLocal, linkArray);
    }
    if (valid) {
      std::set<const MirFunction*> clientFunctions;
      for (const HashClient& client : clients) {
        clientFunctions.insert(client.function);
      }
      for (const MirFunction& function : module.functions) {
        if (!function.body || &function == hash.function ||
            clientFunctions.find(&function) != clientFunctions.end()) {
          continue;
        }
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*function.body, reads, writes);
        if (reads.find(bucket) != reads.end() ||
            writes.find(bucket) != writes.end()) {
          valid = false;
          break;
        }
      }
    }
    if (!valid || !hasPrepend) continue;

    const std::int64_t count =
        powerOfTwoBucketCount(bucketDecl->type.dims[0]);
    hash.returned->op = "&";
    hash.returned->operands[1] = makeIntConst(hash.returned->loc, count - 1);
    hash.returned->metadata["closed_hash_range"] =
        "power-of-two-bucket-capacity";
    hash.function->metadata["closed_hash_range"] = std::to_string(count);
    for (HashClient& client : clients) {
      client.function->metadata["closed_hash_range"] = std::to_string(count);
    }
    return true;
  }
  return false;
}

class ClosedHashRangeWidenPass final : public MirPass {
 public:
  std::string name() const override { return "closed-hash-range-widen"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      HashForm form;
      if (matchHashForm(function, form)) changed |= widenHash(module, form);
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(ClosedHashRangeWidenPass)

}  // namespace mc::mir_detail

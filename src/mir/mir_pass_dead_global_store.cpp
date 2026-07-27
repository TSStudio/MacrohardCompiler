#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

struct GlobalUseSummary {
  std::set<std::string> candidates;
  std::set<std::string> observed;
  std::set<std::string> unsafeStores;
  std::unordered_map<std::string, std::size_t> storeCounts;
};

void analyzeExpr(const MirExpr* expr, GlobalUseSummary& summary);

void analyzeAddressIndices(const MirAddress* address, GlobalUseSummary& summary) {
  if (!address) return;
  for (const MirExprPtr& index : address->indices) analyzeExpr(index.get(), summary);
}

void observeAddress(const MirAddress* address, GlobalUseSummary& summary) {
  if (!address) return;
  if (summary.candidates.count(address->name) != 0) {
    summary.observed.insert(address->name);
  }
  analyzeAddressIndices(address, summary);
}

void analyzeExpr(const MirExpr* expr, GlobalUseSummary& summary) {
  if (!expr) return;
  if (expr->kind == MirExprKind::Load) {
    observeAddress(expr->address.get(), summary);
  } else if (expr->kind == MirExprKind::Address) {
    // Taking an address may expose the object to a call or a later indirect access.
    observeAddress(expr->address.get(), summary);
  } else {
    analyzeAddressIndices(expr->address.get(), summary);
  }
  for (const MirExprPtr& operand : expr->operands) analyzeExpr(operand.get(), summary);
}

void analyzeInit(const MirInit* init, GlobalUseSummary& summary) {
  if (!init) return;
  analyzeExpr(init->expr.get(), summary);
  for (const MirInitPtr& child : init->children) analyzeInit(child.get(), summary);
}

void analyzeStmt(const MirStmt& stmt, GlobalUseSummary& summary) {
  if (stmt.kind == MirStmtKind::Store && stmt.address) {
    analyzeAddressIndices(stmt.address.get(), summary);
    if (summary.candidates.count(stmt.address->name) != 0) {
      ++summary.storeCounts[stmt.address->name];
      if (addressHasSideEffects(*stmt.address) ||
          (stmt.expr && exprHasSideEffects(*stmt.expr))) {
        summary.unsafeStores.insert(stmt.address->name);
      }
    }
  } else {
    // These addresses belong to compound memory operations. Treat them as observable
    // instead of trying to infer which operands each evolving pseudo instruction reads.
    observeAddress(stmt.address.get(), summary);
  }
  observeAddress(stmt.sourceAddress.get(), summary);
  observeAddress(stmt.coefficientAddress.get(), summary);

  analyzeInit(stmt.local.init.get(), summary);
  analyzeExpr(stmt.expr.get(), summary);
  analyzeExpr(stmt.secondaryExpr.get(), summary);
  analyzeExpr(stmt.condition.get(), summary);
  for (const MirExprPtr& operand : stmt.operands) analyzeExpr(operand.get(), summary);
  for (const ParameterInfo& capture : stmt.captures) {
    if (summary.candidates.count(capture.name) != 0) summary.observed.insert(capture.name);
  }

  if (stmt.thenStmt) analyzeStmt(*stmt.thenStmt, summary);
  if (stmt.elseStmt) analyzeStmt(*stmt.elseStmt, summary);
  if (stmt.body) analyzeStmt(*stmt.body, summary);
  for (const MirStmtPtr& child : stmt.statements) analyzeStmt(*child, summary);
}

bool eraseStores(MirStmtPtr& stmt, const std::set<std::string>& deadObjects) {
  if (!stmt) return false;
  bool changed = false;
  if (stmt->kind == MirStmtKind::Store && stmt->address &&
      deadObjects.count(stmt->address->name) != 0) {
    stmt = std::make_unique<MirStmt>();
    stmt->kind = MirStmtKind::Nop;
    return true;
  }
  changed |= eraseStores(stmt->thenStmt, deadObjects);
  changed |= eraseStores(stmt->elseStmt, deadObjects);
  changed |= eraseStores(stmt->body, deadObjects);
  for (MirStmtPtr& child : stmt->statements) changed |= eraseStores(child, deadObjects);
  return changed;
}

class DeadGlobalStorePass final : public MirPass {
 public:
  std::string name() const override { return "dead-global-store"; }

  bool run(MirModule& module) override {
    GlobalUseSummary summary;
    for (const MirDecl& global : module.globals) {
      if (!global.isConst && global.type.isArray()) summary.candidates.insert(global.name);
    }
    if (summary.candidates.empty()) return false;

    for (const MirFunction& function : module.functions) {
      if (function.body) analyzeStmt(*function.body, summary);
    }

    std::set<std::string> deadObjects;
    for (const std::string& name : summary.candidates) {
      if (summary.storeCounts[name] != 0 && summary.observed.count(name) == 0 &&
          summary.unsafeStores.count(name) == 0) {
        deadObjects.insert(name);
      }
    }
    if (deadObjects.empty()) return false;

    for (MirFunction& function : module.functions) {
      eraseStores(function.body, deadObjects);
    }
    module.globals.erase(
        std::remove_if(module.globals.begin(), module.globals.end(),
                       [&](const MirDecl& global) {
                         return deadObjects.count(global.name) != 0;
                       }),
        module.globals.end());
    module.metadata["dead_global_store_count"] = std::to_string(deadObjects.size());
    return true;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(DeadGlobalStorePass)

}  // namespace mc::mir_detail

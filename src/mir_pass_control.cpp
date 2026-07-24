#include "mir_pass_support.h"

namespace mc::mir_detail {

bool simplifyControlStmt(MirStmtPtr& stmt);

bool simplifyControlBlock(MirStmt& block) {
  bool changed = false;
  std::vector<MirStmtPtr> next;
  bool terminated = false;
  for (auto& stmt : block.statements) {
    if (terminated) {
      changed = true;
      continue;
    }
    changed |= simplifyControlStmt(stmt);
    if (stmt->kind == MirStmtKind::Block && stmt->statements.empty()) {
      changed = true;
      continue;
    }
    if (stmt->kind != MirStmtKind::Nop) {
      terminated = stmtTerminates(*stmt);
      next.push_back(std::move(stmt));
    } else {
      changed = true;
    }
  }
  block.statements = std::move(next);
  return changed;
}

bool simplifyControlStmt(MirStmtPtr& stmt) {
  bool changed = false;
  if (stmt->thenStmt) {
    changed |= simplifyControlStmt(stmt->thenStmt);
  }
  if (stmt->elseStmt) {
    changed |= simplifyControlStmt(stmt->elseStmt);
  }
  if (stmt->body) {
    changed |= simplifyControlStmt(stmt->body);
  }
  if (stmt->kind == MirStmtKind::Block) {
    changed |= simplifyControlBlock(*stmt);
  }
  if (stmt->kind == MirStmtKind::If && stmt->condition) {
    bool value = false;
    if (constBool(*stmt->condition, value)) {
      if (value) {
        stmt = stmt->thenStmt ? std::move(stmt->thenStmt) : std::make_unique<MirStmt>();
      } else {
        stmt = stmt->elseStmt ? std::move(stmt->elseStmt) : std::make_unique<MirStmt>();
      }
      if (!stmt) {
        stmt = std::make_unique<MirStmt>();
      }
      changed = true;
    }
  } else if (stmt->kind == MirStmtKind::While && stmt->condition) {
    bool value = false;
    if (constBool(*stmt->condition, value) && !value) {
      stmt = std::make_unique<MirStmt>();
      stmt->kind = MirStmtKind::Nop;
      changed = true;
    }
  }
  return changed;
}

class CfSimplifyPass final : public MirPass {
 public:
  std::string name() const override { return "cf-simplify"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (fn.body) {
        changed |= simplifyControlBlock(*fn.body);
      }
    }
    return changed;
  }
};

bool dceBlock(MirStmt& block, const std::set<std::string>& reads, const std::set<std::string>& writes);

bool dceStmt(MirStmtPtr& stmt, const std::set<std::string>& reads,
             const std::set<std::string>& writes) {
  bool changed = false;
  if (stmt->thenStmt) {
    changed |= dceStmt(stmt->thenStmt, reads, writes);
  }
  if (stmt->elseStmt) {
    changed |= dceStmt(stmt->elseStmt, reads, writes);
  }
  if (stmt->body) {
    changed |= dceStmt(stmt->body, reads, writes);
  }
  if (stmt->kind == MirStmtKind::Block) {
    changed |= dceBlock(*stmt, reads, writes);
  }
  if (stmt->kind == MirStmtKind::Eval && (!stmt->expr || !exprHasSideEffects(*stmt->expr))) {
    stmt = std::make_unique<MirStmt>();
    stmt->kind = MirStmtKind::Nop;
    return true;
  }
  if (stmt->kind == MirStmtKind::Local && reads.find(stmt->local.name) == reads.end() &&
      writes.find(stmt->local.name) == writes.end() &&
      (!stmt->local.init || !initHasSideEffects(*stmt->local.init))) {
    stmt = std::make_unique<MirStmt>();
    stmt->kind = MirStmtKind::Nop;
    return true;
  }
  return changed;
}

bool dceBlock(MirStmt& block, const std::set<std::string>& reads,
              const std::set<std::string>& writes) {
  bool changed = false;
  std::vector<MirStmtPtr> next;
  bool terminated = false;
  for (auto& stmt : block.statements) {
    if (terminated) {
      changed = true;
      continue;
    }
    changed |= dceStmt(stmt, reads, writes);
    if (stmt->kind != MirStmtKind::Nop) {
      terminated = stmtTerminates(*stmt);
      next.push_back(std::move(stmt));
    } else {
      changed = true;
    }
  }
  block.statements = std::move(next);
  return changed;
}

class DcePass final : public MirPass {
 public:
  std::string name() const override { return "dce"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& fn : module.functions) {
      if (!fn.body) {
        continue;
      }
      std::set<std::string> reads;
      std::set<std::string> writes;
      collectStmtReadsWrites(*fn.body, reads, writes);
      changed |= dceBlock(*fn.body, reads, writes);
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(CfSimplifyPass)
MC_DEFINE_MIR_PASS_FACTORY(DcePass)

}  // namespace mc::mir_detail

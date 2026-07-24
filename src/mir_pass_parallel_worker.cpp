#include "mir_pass_support.h"

namespace mc::mir_detail {

class ParallelOutlinePass final : public MirPass {
 public:
  std::string name() const override { return "parallel-outline"; }

  bool run(MirModule& module) override {
    std::set<std::string> globals;
    std::unordered_map<std::string, Type> globalTypes;
    for (const MirDecl& global : module.globals) {
      globals.insert(global.name);
      globalTypes[global.name] = global.type;
    }
    std::vector<MirFunction> workers;
    std::size_t nextWorker = 0;
    bool changed = false;
    const std::size_t sourceFunctions = module.functions.size();
    for (std::size_t index = 0; index < sourceFunctions; ++index) {
      MirFunction& function = module.functions[index];
      std::unordered_map<std::string, Type> types = globalTypes;
      std::set<std::string> visibleGlobals = globals;
      for (const ParameterInfo& parameter : function.params) {
        types[parameter.name] = parameter.type;
        visibleGlobals.erase(parameter.name);
      }
      std::set<std::string> localNames;
      if (function.body) collectDeclaredNames(*function.body, localNames);
      for (const std::string& local : localNames) visibleGlobals.erase(local);
      if (function.body) collectFunctionTypes(*function.body, types);
      if (function.metadata["parallel_worker"] != "true") {
        std::set<std::string> noLiveAfter;
        changed |= outlineParallelChildren(function.body, function, types, visibleGlobals,
                                           noLiveAfter, workers, nextWorker);
      }
    }
    for (MirFunction& worker : workers) module.functions.push_back(std::move(worker));
    return changed;
  }
};

bool unrollParallelWorker(MirFunction& function) {
  if (function.metadata["parallel_worker"] != "true" || !function.body ||
      function.body->kind != MirStmtKind::Block ||
      function.body->statements.size() != 2) {
    return false;
  }
  MirStmt& loop = *function.body->statements.front();
  if (loop.kind != MirStmtKind::While || !loop.body ||
      loop.body->kind != MirStmtKind::Block ||
      loop.metadata["parallel_worker_loop"] != "true" ||
      loop.metadata["canonical"] != "true" || loop.metadata["step"] != "1" ||
      !loop.metadata["partial_unroll"].empty() || !loop.condition ||
      loop.condition->kind != MirExprKind::Binary ||
      loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
      stmtHasCall(*loop.body) || !stmtContainsLoop(*loop.body) ||
      statementCost(*loop.body) > 192) {
    return false;
  }

  MirStmtPtr first = std::move(loop.body);
  MirStmtPtr second = cloneMirStmt(*first);
  MirStmtPtr third = cloneMirStmt(*first);
  MirStmtPtr fourth = cloneMirStmt(*first);
  first->metadata["parallel_worker_unroll_iteration"] = "0";
  second->metadata["parallel_worker_unroll_iteration"] = "1";
  third->metadata["parallel_worker_unroll_iteration"] = "2";
  fourth->metadata["parallel_worker_unroll_iteration"] = "3";

  loop.body = std::make_unique<MirStmt>();
  loop.body->kind = MirStmtKind::Block;
  loop.body->loc = loop.loc;
  loop.body->statements.push_back(std::move(first));
  loop.body->statements.push_back(makePartialUnrollGuard(loop));
  loop.body->statements.push_back(std::move(second));
  loop.body->statements.push_back(makePartialUnrollGuard(loop));
  loop.body->statements.push_back(std::move(third));
  loop.body->statements.push_back(makePartialUnrollGuard(loop));
  loop.body->statements.push_back(std::move(fourth));
  loop.metadata["partial_unroll"] = "4-parallel-worker";
  function.metadata["parallel_worker_unroll"] = "4-guarded-sequential";
  return true;
}

class ParallelWorkerUnrollPass final : public MirPass {
 public:
  std::string name() const override { return "parallel-worker-unroll"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= unrollParallelWorker(function);
    }
    return changed;
  }
};


MC_DEFINE_MIR_PASS_FACTORY(ParallelOutlinePass)
MC_DEFINE_MIR_PASS_FACTORY(ParallelWorkerUnrollPass)

}  // namespace mc::mir_detail

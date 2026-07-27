#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

constexpr std::int64_t kAffineSummaryTableSize = 1 << 24;
constexpr std::int64_t kAffineSummaryValidWords = kAffineSummaryTableSize / 32;
constexpr std::int64_t kSummaryConstant = 1;
constexpr std::int64_t kSummaryAffine = 2;

struct AffineSummaryProof {
  std::size_t accumulator = 0;
  std::size_t state = 0;
  std::vector<std::string> globalKeys;
  std::size_t recursiveReturns = 0;
  std::size_t terminalReturns = 0;
};

MirStmtPtr summaryBlock(SourceLocation loc) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::Block;
  result->loc = loc;
  return result;
}

MirStmtPtr summaryLocal(SourceLocation loc, const std::string& name, MirExprPtr value) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::Local;
  result->loc = loc;
  result->local.loc = loc;
  result->local.name = name;
  result->local.type = Type::intType();
  result->local.init = std::make_unique<MirInit>();
  result->local.init->kind = MirInitKind::Expr;
  result->local.init->loc = loc;
  result->local.init->expr = std::move(value);
  return result;
}

MirStmtPtr summaryIf(SourceLocation loc, MirExprPtr condition, MirStmtPtr thenStmt) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::If;
  result->loc = loc;
  result->condition = std::move(condition);
  result->thenStmt = std::move(thenStmt);
  return result;
}

MirStmtPtr summaryReturn(SourceLocation loc, MirExprPtr value) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::Return;
  result->loc = loc;
  result->expr = std::move(value);
  return result;
}

MirExprPtr summaryArrayLoad(SourceLocation loc, const std::string& name,
                            const Type& tableType, MirExprPtr index) {
  auto address = std::make_unique<MirAddress>();
  address->loc = loc;
  address->name = name;
  address->type = tableType;
  address->indices.push_back(std::move(index));
  auto result = std::make_unique<MirExpr>();
  result->kind = MirExprKind::Load;
  result->loc = loc;
  result->type = Type::intType();
  result->address = std::move(address);
  return result;
}

MirStmtPtr summaryArrayStore(SourceLocation loc, const std::string& name,
                             const Type& tableType, MirExprPtr index,
                             MirExprPtr value) {
  auto result = std::make_unique<MirStmt>();
  result->kind = MirStmtKind::Store;
  result->loc = loc;
  result->address = std::make_unique<MirAddress>();
  result->address->loc = loc;
  result->address->name = name;
  result->address->type = tableType;
  result->address->indices.push_back(std::move(index));
  result->expr = std::move(value);
  return result;
}

bool accumulatorOffset(const MirExpr& expr, const std::string& accumulator,
                       std::int64_t& offset) {
  const std::string* loaded = scalarLoadName(&expr);
  if (loaded && *loaded == accumulator) {
    offset = 0;
    return true;
  }
  if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) return false;
  if (expr.op == "+") {
    if (accumulatorOffset(*expr.operands[0], accumulator, offset) &&
        isScalarConst(*expr.operands[1])) {
      offset += intValue(*expr.operands[1]);
      return true;
    }
    if (isScalarConst(*expr.operands[0]) &&
        accumulatorOffset(*expr.operands[1], accumulator, offset)) {
      offset += intValue(*expr.operands[0]);
      return true;
    }
  }
  if (expr.op == "-" &&
      accumulatorOffset(*expr.operands[0], accumulator, offset) &&
      isScalarConst(*expr.operands[1])) {
    offset -= intValue(*expr.operands[1]);
    return true;
  }
  return false;
}

bool proveSummaryStmt(const MirStmt& stmt, const MirFunction& function,
                      std::size_t accumulator, AffineSummaryProof& proof) {
  const std::string& accumulatorName = function.params[accumulator].name;
  if (stmt.kind == MirStmtKind::Nop) return true;
  if (stmt.kind == MirStmtKind::Block) {
    return std::all_of(stmt.statements.begin(), stmt.statements.end(),
                       [&](const MirStmtPtr& child) {
                         return child &&
                                proveSummaryStmt(*child, function, accumulator, proof);
                       });
  }
  if (stmt.kind == MirStmtKind::If) {
    if (!stmt.condition || exprHasSideEffects(*stmt.condition) ||
        exprReadsName(stmt.condition.get(), accumulatorName) ||
        !stmt.thenStmt ||
        !proveSummaryStmt(*stmt.thenStmt, function, accumulator, proof)) {
      return false;
    }
    return !stmt.elseStmt ||
           proveSummaryStmt(*stmt.elseStmt, function, accumulator, proof);
  }
  if (stmt.kind != MirStmtKind::Return || !stmt.expr) return false;

  if (stmt.expr->kind == MirExprKind::Call) {
    const MirExpr& call = *stmt.expr;
    if (call.callee != function.name ||
        call.operands.size() != function.params.size()) {
      return false;
    }
    std::int64_t offset = 0;
    if (!accumulatorOffset(*call.operands[accumulator], accumulatorName, offset)) {
      return false;
    }
    for (std::size_t i = 0; i < call.operands.size(); ++i) {
      if (i == accumulator) continue;
      if (exprHasSideEffects(*call.operands[i]) ||
          exprReadsName(call.operands[i].get(), accumulatorName)) {
        return false;
      }
    }
    ++proof.recursiveReturns;
    return true;
  }

  if (exprHasSideEffects(*stmt.expr)) return false;
  std::int64_t offset = 0;
  if (!accumulatorOffset(*stmt.expr, accumulatorName, offset) &&
      exprReadsName(stmt.expr.get(), accumulatorName)) {
    return false;
  }
  ++proof.terminalReturns;
  return true;
}

bool proveAffineSummary(const MirModule& module, const MirFunction& function,
                        AffineSummaryProof& proof) {
  if (!function.body || function.metadata.count("affine_summary") != 0 ||
      function.returnType.scalar != ScalarKind::Int ||
      !function.returnType.isScalar() || function.params.size() < 2 ||
      std::any_of(function.params.begin(), function.params.end(),
                  [](const ParameterInfo& parameter) {
                    return parameter.type.scalar != ScalarKind::Int ||
                           !parameter.type.isScalar();
                  })) {
    return false;
  }

  std::set<std::string> reads;
  std::set<std::string> writes;
  collectStmtReadsWrites(*function.body, reads, writes);
  for (const MirDecl& global : module.globals) {
    if (writes.count(global.name) != 0) return false;
    if (!global.isConst && global.type.scalar == ScalarKind::Int &&
        global.type.isScalar() && reads.count(global.name) != 0) {
      proof.globalKeys.push_back(global.name);
    }
  }

  for (std::size_t accumulator = 0; accumulator < function.params.size();
       ++accumulator) {
    AffineSummaryProof candidate;
    candidate.accumulator = accumulator;
    candidate.globalKeys = proof.globalKeys;
    if (!proveSummaryStmt(*function.body, function, accumulator, candidate) ||
        candidate.recursiveReturns == 0 || candidate.terminalReturns == 0) {
      continue;
    }
    std::vector<std::size_t> states;
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      if (i != accumulator) states.push_back(i);
    }
    if (states.size() != 1) continue;
    candidate.state = states.front();
    proof = std::move(candidate);
    return true;
  }
  return false;
}

std::string summaryPrefix(const MirModule& module, const MirFunction& function) {
  std::set<std::string> names;
  for (const MirDecl& global : module.globals) names.insert(global.name);
  for (const MirFunction& item : module.functions) names.insert(item.name);
  std::string base = "__mc_affine_summary_" + function.name;
  std::string result = base;
  for (std::size_t suffix = 1; names.count(result) != 0; ++suffix) {
    result = base + "_" + std::to_string(suffix);
  }
  return result;
}

void addSummaryGlobal(MirModule& module, SourceLocation loc,
                      const std::string& name, const Type& type) {
  MirDecl global;
  global.loc = loc;
  global.name = name;
  global.type = type;
  global.metadata["affine_summary"] = "cache";
  module.globals.push_back(std::move(global));
}

MirExprPtr stateInRange(SourceLocation loc, const std::string& state) {
  return makeBinaryExpr(
      loc, "&&",
      makeBinaryExpr(loc, ">=", makeScalarLoad(loc, state, Type::intType()),
                     makeIntConst(loc, 0)),
      makeBinaryExpr(loc, "<", makeScalarLoad(loc, state, Type::intType()),
                     makeIntConst(loc, kAffineSummaryTableSize)));
}

struct SummaryStorage {
  Type tableType;
  Type validType;
  std::string validTable;
  std::string kindTable;
  std::string valueTable;
  std::vector<std::string> configuredKeys;
  std::string initialized;
  std::string lastKind;
  std::string lastValue;
};

MirExprPtr summaryValidWord(SourceLocation loc, const std::string& state) {
  return makeBinaryExpr(
      loc, ">>", makeScalarLoad(loc, state, Type::intType()),
      makeIntConst(loc, 5));
}

MirExprPtr summaryValidMask(SourceLocation loc, const std::string& state) {
  return makeBinaryExpr(
      loc, "<<", makeIntConst(loc, 1),
      makeBinaryExpr(
          loc, "&", makeScalarLoad(loc, state, Type::intType()),
          makeIntConst(loc, 31)));
}

MirExprPtr cacheEntryValid(SourceLocation loc, const SummaryStorage& storage,
                           const std::string& state) {
  return makeBinaryExpr(
      loc, "!=",
      makeBinaryExpr(
          loc, "&",
          summaryArrayLoad(loc, storage.validTable, storage.validType,
                           summaryValidWord(loc, state)),
          summaryValidMask(loc, state)),
      makeIntConst(loc, 0));
}

void appendSummaryCommit(MirStmt& block, SourceLocation loc,
                         const SummaryStorage& storage,
                         const std::string& state) {
  auto commit = summaryBlock(loc);
  commit->statements.push_back(summaryArrayStore(
      loc, storage.valueTable, storage.tableType,
      makeScalarLoad(loc, state, Type::intType()),
      makeScalarLoad(loc, storage.lastValue, Type::intType())));
  commit->statements.push_back(summaryArrayStore(
      loc, storage.validTable, storage.validType, summaryValidWord(loc, state),
      makeBinaryExpr(
          loc, "|",
          summaryArrayLoad(loc, storage.validTable, storage.validType,
                           summaryValidWord(loc, state)),
          summaryValidMask(loc, state))));
  auto markAffine = summaryBlock(loc);
  markAffine->statements.push_back(summaryArrayStore(
      loc, storage.kindTable, storage.validType, summaryValidWord(loc, state),
      makeBinaryExpr(
          loc, "|",
          summaryArrayLoad(loc, storage.kindTable, storage.validType,
                           summaryValidWord(loc, state)),
          summaryValidMask(loc, state))));
  commit->statements.push_back(summaryIf(
      loc,
      makeBinaryExpr(
          loc, "==",
          makeScalarLoad(loc, storage.lastKind, Type::intType()),
          makeIntConst(loc, kSummaryAffine)),
      std::move(markAffine)));
  block.statements.push_back(summaryIf(
      loc,
      makeBinaryExpr(
          loc, "&&", stateInRange(loc, state),
          makeBinaryExpr(
              loc, "!=",
              makeScalarLoad(loc, storage.lastKind, Type::intType()),
              makeIntConst(loc, 0))),
      std::move(commit)));
}

void rewriteSummaryReturns(MirStmtPtr& stmt, const MirFunction& function,
                           const AffineSummaryProof& proof,
                           const SummaryStorage& storage,
                           const std::string& prefix, std::size_t& temporary) {
  if (!stmt) return;
  if (stmt->kind == MirStmtKind::Return && stmt->expr) {
    SourceLocation loc = stmt->loc;
    const std::string& accumulator = function.params[proof.accumulator].name;
    const std::string& state = function.params[proof.state].name;
    auto replacement = summaryBlock(loc);
    std::string result = prefix + "_result_" + std::to_string(temporary++);

    if (stmt->expr->kind == MirExprKind::Call &&
        stmt->expr->callee == function.name) {
      std::int64_t offset = 0;
      accumulatorOffset(*stmt->expr->operands[proof.accumulator], accumulator,
                        offset);
      replacement->statements.push_back(
          summaryLocal(loc, result, std::move(stmt->expr)));
      if (offset != 0) {
        auto adjust = summaryBlock(loc);
        adjust->statements.push_back(makeScalarStore(
            loc, storage.lastValue, Type::intType(),
            makeBinaryExpr(
                loc, "+",
                makeScalarLoad(loc, storage.lastValue, Type::intType()),
                makeIntConst(loc, offset))));
        replacement->statements.push_back(summaryIf(
            loc,
            makeBinaryExpr(
                loc, "==",
                makeScalarLoad(loc, storage.lastKind, Type::intType()),
                makeIntConst(loc, kSummaryAffine)),
            std::move(adjust)));
      }
    } else {
      std::int64_t offset = 0;
      bool affine = accumulatorOffset(*stmt->expr, accumulator, offset);
      replacement->statements.push_back(
          summaryLocal(loc, result, std::move(stmt->expr)));
      replacement->statements.push_back(makeScalarStore(
          loc, storage.lastKind, Type::intType(),
          makeIntConst(loc, affine ? kSummaryAffine : kSummaryConstant)));
      replacement->statements.push_back(makeScalarStore(
          loc, storage.lastValue, Type::intType(),
          affine ? makeIntConst(loc, offset)
                 : makeScalarLoad(loc, result, Type::intType())));
    }

    appendSummaryCommit(*replacement, loc, storage, state);
    replacement->statements.push_back(
        summaryReturn(loc, makeScalarLoad(loc, result, Type::intType())));
    replacement->metadata["affine_summary"] = "commit";
    stmt = std::move(replacement);
    return;
  }

  rewriteSummaryReturns(stmt->thenStmt, function, proof, storage, prefix,
                        temporary);
  rewriteSummaryReturns(stmt->elseStmt, function, proof, storage, prefix,
                        temporary);
  rewriteSummaryReturns(stmt->body, function, proof, storage, prefix, temporary);
  for (MirStmtPtr& child : stmt->statements) {
    rewriteSummaryReturns(child, function, proof, storage, prefix, temporary);
  }
}

bool applyAffineSummary(MirModule& module, MirFunction& function,
                        const AffineSummaryProof& proof) {
  SourceLocation loc = function.loc;
  std::string prefix = summaryPrefix(module, function);
  SummaryStorage storage;
  storage.tableType = Type::intType();
  storage.tableType.dims.push_back(kAffineSummaryTableSize);
  storage.validType = Type::intType();
  storage.validType.dims.push_back(kAffineSummaryValidWords);
  storage.validTable = prefix + "_valid";
  storage.kindTable = prefix + "_kind";
  storage.valueTable = prefix + "_value";
  storage.initialized = prefix + "_initialized";
  storage.lastKind = prefix + "_last_kind";
  storage.lastValue = prefix + "_last_value";
  for (std::size_t i = 0; i < proof.globalKeys.size(); ++i) {
    storage.configuredKeys.push_back(prefix + "_configured_key_" +
                                     std::to_string(i));
  }
  addSummaryGlobal(module, loc, storage.validTable, storage.validType);
  addSummaryGlobal(module, loc, storage.kindTable, storage.validType);
  addSummaryGlobal(module, loc, storage.valueTable, storage.tableType);
  for (const std::string& key : storage.configuredKeys) {
    addSummaryGlobal(module, loc, key, Type::intType());
  }
  addSummaryGlobal(module, loc, storage.initialized, Type::intType());
  addSummaryGlobal(module, loc, storage.lastKind, Type::intType());
  addSummaryGlobal(module, loc, storage.lastValue, Type::intType());

  std::size_t temporary = 0;
  rewriteSummaryReturns(function.body, function, proof, storage, prefix,
                        temporary);

  const std::string& state = function.params[proof.state].name;
  const std::string& accumulator = function.params[proof.accumulator].name;
  auto outer = summaryBlock(loc);

  MirExprPtr configurationChanged = makeBinaryExpr(
      loc, "==", makeScalarLoad(loc, storage.initialized, Type::intType()),
      makeIntConst(loc, 0));
  for (std::size_t i = 0; i < proof.globalKeys.size(); ++i) {
    configurationChanged = makeBinaryExpr(
        loc, "||", std::move(configurationChanged),
        makeBinaryExpr(
            loc, "!=",
            makeScalarLoad(loc, storage.configuredKeys[i], Type::intType()),
            makeScalarLoad(loc, proof.globalKeys[i], Type::intType())));
  }
  auto reset = summaryBlock(loc);
  std::string clearIndex = prefix + "_clear";
  reset->statements.push_back(
      summaryLocal(loc, clearIndex, makeIntConst(loc, 0)));
  auto clearLoop = std::make_unique<MirStmt>();
  clearLoop->kind = MirStmtKind::While;
  clearLoop->loc = loc;
  clearLoop->condition = makeBinaryExpr(
      loc, "<", makeScalarLoad(loc, clearIndex, Type::intType()),
      makeIntConst(loc, kAffineSummaryValidWords));
  clearLoop->body = summaryBlock(loc);
  clearLoop->body->statements.push_back(summaryArrayStore(
      loc, storage.validTable, storage.validType,
      makeScalarLoad(loc, clearIndex, Type::intType()), makeIntConst(loc, 0)));
  clearLoop->body->statements.push_back(summaryArrayStore(
      loc, storage.kindTable, storage.validType,
      makeScalarLoad(loc, clearIndex, Type::intType()), makeIntConst(loc, 0)));
  clearLoop->body->statements.push_back(makeScalarStore(
      loc, clearIndex, Type::intType(),
      makeBinaryExpr(
          loc, "+", makeScalarLoad(loc, clearIndex, Type::intType()),
          makeIntConst(loc, 1))));
  clearLoop->metadata["affine_summary"] = "configuration-reset";
  reset->statements.push_back(std::move(clearLoop));
  for (std::size_t i = 0; i < proof.globalKeys.size(); ++i) {
    reset->statements.push_back(makeScalarStore(
        loc, storage.configuredKeys[i], Type::intType(),
        makeScalarLoad(loc, proof.globalKeys[i], Type::intType())));
  }
  reset->statements.push_back(makeScalarStore(
      loc, storage.initialized, Type::intType(), makeIntConst(loc, 1)));
  outer->statements.push_back(
      summaryIf(loc, std::move(configurationChanged), std::move(reset)));

  MirExprPtr hit = makeBinaryExpr(
      loc, "&&", stateInRange(loc, state),
      cacheEntryValid(loc, storage, state));
  auto cached = summaryBlock(loc);
  cached->statements.push_back(makeScalarStore(
      loc, storage.lastKind, Type::intType(),
      std::make_unique<MirExpr>()));
  MirExprPtr& cachedKind = cached->statements.back()->expr;
  cachedKind->kind = MirExprKind::Select;
  cachedKind->loc = loc;
  cachedKind->type = Type::intType();
  cachedKind->operands.push_back(makeBinaryExpr(
      loc, "!=",
      makeBinaryExpr(
          loc, "&",
          summaryArrayLoad(loc, storage.kindTable, storage.validType,
                           summaryValidWord(loc, state)),
          summaryValidMask(loc, state)),
      makeIntConst(loc, 0)));
  cachedKind->operands.push_back(makeIntConst(loc, kSummaryAffine));
  cachedKind->operands.push_back(makeIntConst(loc, kSummaryConstant));
  cached->statements.push_back(makeScalarStore(
      loc, storage.lastValue, Type::intType(),
      summaryArrayLoad(loc, storage.valueTable, storage.tableType,
                       makeScalarLoad(loc, state, Type::intType()))));
  auto affineReturn = summaryBlock(loc);
  affineReturn->statements.push_back(summaryReturn(
      loc, makeBinaryExpr(
               loc, "+", makeScalarLoad(loc, accumulator, Type::intType()),
               makeScalarLoad(loc, storage.lastValue, Type::intType()))));
  cached->statements.push_back(summaryIf(
      loc,
      makeBinaryExpr(loc, "==",
                     makeScalarLoad(loc, storage.lastKind, Type::intType()),
                     makeIntConst(loc, kSummaryAffine)),
      std::move(affineReturn)));
  cached->statements.push_back(summaryReturn(
      loc, makeScalarLoad(loc, storage.lastValue, Type::intType())));
  outer->statements.push_back(summaryIf(loc, std::move(hit), std::move(cached)));
  outer->statements.push_back(std::move(function.body));
  outer->metadata["affine_summary"] = "persistent-dense-state-cache";
  function.body = std::move(outer);
  function.metadata["affine_summary"] = "tail-recurrence";
  function.metadata["affine_summary_state"] = state;
  function.metadata["affine_summary_accumulator"] = accumulator;
  function.metadata["affine_summary_table_size"] =
      std::to_string(kAffineSummaryTableSize);
  function.metadata["affine_summary_global_keys"] =
      std::to_string(proof.globalKeys.size());
  function.metadata["affine_summary_kinds"] =
      "constant,accumulator-plus-offset";
  return true;
}

class AffineRecurrenceSummaryPass final : public MirPass {
 public:
  std::string name() const override { return "affine-recurrence-summary"; }

  bool run(MirModule& module) override {
    std::vector<std::pair<std::size_t, AffineSummaryProof>> candidates;
    for (std::size_t i = 0; i < module.functions.size(); ++i) {
      AffineSummaryProof proof;
      if (proveAffineSummary(module, module.functions[i], proof)) {
        candidates.emplace_back(i, std::move(proof));
      }
    }
    bool changed = false;
    for (auto& candidate : candidates) {
      changed |= applyAffineSummary(module, module.functions[candidate.first],
                                    candidate.second);
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(AffineRecurrenceSummaryPass)

}  // namespace mc::mir_detail

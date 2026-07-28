#include "mir_pass_support.h"

#include <set>

namespace mc::mir_detail {
namespace {

struct LoopInfo {
  const MirStmt* statement = nullptr;
  const MirStmt* body = nullptr;
  std::string induction;
  const MirExpr* upper = nullptr;
};

struct StencilSummary {
  MirFunction* function = nullptr;
  std::size_t inputParameter = 0;
  std::size_t outputParameter = 0;
  std::size_t kernelParameter = 0;
  MirExprPtr rows;
  MirExprPtr columns;
  MirExprPtr kernelSize;
  MirExprPtr padding;
  MirExprPtr repetitions;
};

bool sameExpr(const MirExpr& lhs, const MirExpr& rhs) {
  return sameVectorExpr(lhs, rhs);
}

bool canonicalLoop(const MirStmt* statement, LoopInfo& result) {
  if (!statement || statement->kind != MirStmtKind::While ||
      !statement->body || statement->body->kind != MirStmtKind::Block ||
      !statement->condition ||
      statement->condition->kind != MirExprKind::Binary ||
      statement->condition->operands.size() != 2 ||
      !canonicalZeroBasedUnitLoop(*statement, result.induction)) {
    return false;
  }
  result.statement = statement;
  result.body = statement->body.get();
  result.upper = statement->condition->operands[1].get();
  return result.upper && !exprHasSideEffects(*result.upper);
}

const MirStmt* uniqueDirectLoop(const MirStmt& block) {
  const MirStmt* loop = nullptr;
  for (const MirStmtPtr& statement : block.statements) {
    if (statement->kind != MirStmtKind::While) continue;
    if (loop) return nullptr;
    loop = statement.get();
  }
  return loop;
}

bool isIncrement(const MirStmt& statement, const std::string& induction) {
  std::string step;
  return statement.kind == MirStmtKind::Store &&
         isScalarAddressOf(statement.address.get(), induction) &&
         matchStepExpr(statement.expr.get(), induction, step) && step == "1";
}

bool hasOneLatch(const MirStmt& body, const std::string& induction) {
  int count = 0;
  for (const MirStmtPtr& statement : body.statements) {
    if (isIncrement(*statement, induction)) ++count;
  }
  return count == 1;
}

void collectLocalDefinitions(
    const MirStmt& block,
    std::unordered_map<std::string, MirExprPtr>& definitions) {
  for (const MirStmtPtr& statement : block.statements) {
    if (statement->kind == MirStmtKind::Local && statement->local.init &&
        statement->local.init->kind == MirInitKind::Expr &&
        statement->local.init->expr &&
        !exprHasSideEffects(*statement->local.init->expr)) {
      definitions[statement->local.name] =
          cloneMirExpr(*statement->local.init->expr);
    }
  }
}

MirExprPtr expandExpr(
    const MirExpr& expression,
    const std::unordered_map<std::string, MirExprPtr>& definitions,
    std::set<std::string>& active) {
  const std::string* loaded = scalarLoadName(&expression);
  if (loaded) {
    auto found = definitions.find(*loaded);
    if (found != definitions.end() && active.insert(*loaded).second) {
      MirExprPtr result = expandExpr(*found->second, definitions, active);
      active.erase(*loaded);
      return result;
    }
  }
  MirExprPtr result = cloneMirExpr(expression);
  if (result->address) {
    for (MirExprPtr& index : result->address->indices) {
      index = expandExpr(*index, definitions, active);
    }
  }
  for (MirExprPtr& operand : result->operands) {
    operand = expandExpr(*operand, definitions, active);
  }
  return result;
}

MirExprPtr expandExpr(
    const MirExpr& expression,
    const std::unordered_map<std::string, MirExprPtr>& definitions) {
  std::set<std::string> active;
  return expandExpr(expression, definitions, active);
}

MirExprPtr load(SourceLocation loc, const std::string& name) {
  return makeScalarLoad(loc, name, Type::intType());
}

MirExprPtr binary(SourceLocation loc, const std::string& op,
                  MirExprPtr lhs, MirExprPtr rhs) {
  return makeBinaryExpr(loc, op, std::move(lhs), std::move(rhs));
}

MirExprPtr linearIndex(SourceLocation loc, const std::string& row,
                       const std::string& column, const MirExpr& width) {
  return binary(
      loc, "+",
      binary(loc, "*", load(loc, row), cloneMirExpr(width)),
      load(loc, column));
}

MirExprPtr coordinate(SourceLocation loc, const std::string& outer,
                      const std::string& kernel, const MirExpr& padding) {
  return binary(loc, "-",
                binary(loc, "+", load(loc, outer), load(loc, kernel)),
                cloneMirExpr(padding));
}

const MirStmt* findOutputStore(
    const MirStmt& body, const std::set<std::string>& arrays,
    const std::string& row, const std::string& column, const MirExpr& width,
    const std::unordered_map<std::string, MirExprPtr>& definitions) {
  MirExprPtr expected = linearIndex(body.loc, row, column, width);
  const MirStmt* result = nullptr;
  for (const MirStmtPtr& statement : body.statements) {
    if (statement->kind != MirStmtKind::Store || !statement->address ||
        statement->address->indices.empty()) {
      continue;
    }
    if (result || !arrays.count(statement->address->name) ||
        statement->address->indices.size() != 1) {
      return nullptr;
    }
    MirExprPtr index =
        expandExpr(*statement->address->indices[0], definitions);
    if (!sameExpr(*index, *expected)) return nullptr;
    result = statement.get();
  }
  return result;
}

const MirStmt* findOnlyIf(const MirStmt& body) {
  const MirStmt* result = nullptr;
  for (const MirStmtPtr& statement : body.statements) {
    if (statement->kind != MirStmtKind::If) continue;
    if (result) return nullptr;
    result = statement.get();
  }
  return result;
}

void collectStores(const MirStmt& statement,
                   std::vector<const MirStmt*>& stores) {
  if (statement.kind == MirStmtKind::Store) stores.push_back(&statement);
  if (statement.thenStmt) collectStores(*statement.thenStmt, stores);
  if (statement.elseStmt) collectStores(*statement.elseStmt, stores);
  if (statement.body) collectStores(*statement.body, stores);
  for (const MirStmtPtr& child : statement.statements) {
    collectStores(*child, stores);
  }
}

bool compare(const MirExpr& expression, const std::string& op,
             const MirExpr& lhs, const MirExpr& rhs) {
  return expression.kind == MirExprKind::Binary && expression.op == op &&
         expression.operands.size() == 2 &&
         sameExpr(*expression.operands[0], lhs) &&
         sameExpr(*expression.operands[1], rhs);
}

void flattenAnd(const MirExpr& expression,
                std::vector<const MirExpr*>& terms) {
  if (expression.kind == MirExprKind::Binary && expression.op == "&&" &&
      expression.operands.size() == 2) {
    flattenAnd(*expression.operands[0], terms);
    flattenAnd(*expression.operands[1], terms);
  } else {
    terms.push_back(&expression);
  }
}

bool provesBounds(
    const MirExpr& condition, const MirExpr& rowCoordinate,
    const MirExpr& columnCoordinate, const MirExpr& rows,
    const MirExpr& columns,
    const std::unordered_map<std::string, MirExprPtr>& definitions) {
  MirExprPtr expanded = expandExpr(condition, definitions);
  MirExprPtr zero = makeIntConst(condition.loc, 0);
  std::vector<const MirExpr*> terms;
  flattenAnd(*expanded, terms);
  bool rowLower = false;
  bool rowUpper = false;
  bool columnLower = false;
  bool columnUpper = false;
  for (const MirExpr* term : terms) {
    rowLower |= compare(*term, ">=", rowCoordinate, *zero);
    rowUpper |= compare(*term, "<", rowCoordinate, rows);
    columnLower |= compare(*term, ">=", columnCoordinate, *zero);
    columnUpper |= compare(*term, "<", columnCoordinate, columns);
  }
  return rowLower && rowUpper && columnLower && columnUpper;
}

bool arrayLoadAt(
    const MirExpr* expression, const std::string& array,
    const MirExpr& expected,
    const std::unordered_map<std::string, MirExprPtr>& definitions) {
  if (!expression || expression->kind != MirExprKind::Load ||
      !expression->address || expression->address->name != array ||
      expression->address->indices.size() != 1) {
    return false;
  }
  MirExprPtr index =
      expandExpr(*expression->address->indices[0], definitions);
  return sameExpr(*index, expected);
}

bool macMatches(
    const MirStmt& update, const std::string& accumulator,
    const std::string& input, const std::string& kernel,
    const MirExpr& inputIndex, const MirExpr& kernelIndex,
    const std::unordered_map<std::string, MirExprPtr>& definitions) {
  if (!isScalarAddressOf(update.address.get(), accumulator) ||
      !update.expr || update.expr->kind != MirExprKind::Binary ||
      update.expr->op != "+" || update.expr->operands.size() != 2) {
    return false;
  }
  const MirExpr* product = nullptr;
  for (int side = 0; side < 2; ++side) {
    if (isLoadOf(update.expr->operands[side].get(), accumulator)) {
      product = update.expr->operands[1 - side].get();
    }
  }
  if (!product || product->kind != MirExprKind::Binary ||
      product->op != "*" || product->operands.size() != 2) {
    return false;
  }
  return (arrayLoadAt(product->operands[0].get(), input, inputIndex,
                      definitions) &&
          arrayLoadAt(product->operands[1].get(), kernel, kernelIndex,
                      definitions)) ||
         (arrayLoadAt(product->operands[1].get(), input, inputIndex,
                      definitions) &&
          arrayLoadAt(product->operands[0].get(), kernel, kernelIndex,
                      definitions));
}

bool oddKernel(const MirExpr& size, const MirExpr& padding) {
  if (!isScalarConst(size) || !isScalarConst(padding)) return false;
  const std::int64_t width = intValue(size);
  const std::int64_t pad = intValue(padding);
  return width >= 3 && width <= 15 && (width & 1) != 0 &&
         pad >= 1 && 2 * pad + 1 == width;
}

bool matchStencil(MirFunction& function, StencilSummary& result) {
  if (!function.returnType.isVoid() || !function.body ||
      function.body->kind != MirStmtKind::Block || stmtHasCall(*function.body) ||
      stmtHasBreakOrContinue(*function.body)) {
    return false;
  }
  std::set<std::string> arrays;
  std::vector<std::size_t> arrayParameters;
  for (std::size_t index = 0; index < function.params.size(); ++index) {
    if (function.params[index].type.scalar == ScalarKind::Int &&
        function.params[index].type.dims.size() == 1) {
      arrays.insert(function.params[index].name);
      arrayParameters.push_back(index);
    }
  }
  if (arrayParameters.size() < 3) return false;

  LoopInfo repeat;
  LoopInfo row;
  LoopInfo column;
  LoopInfo kernelRow;
  LoopInfo kernelColumn;
  if (!canonicalLoop(uniqueDirectLoop(*function.body), repeat) ||
      !canonicalLoop(uniqueDirectLoop(*repeat.body), row) ||
      !canonicalLoop(uniqueDirectLoop(*row.body), column) ||
      !canonicalLoop(uniqueDirectLoop(*column.body), kernelRow) ||
      !canonicalLoop(uniqueDirectLoop(*kernelRow.body), kernelColumn) ||
      !sameExpr(*row.upper, *column.upper) ||
      !sameExpr(*kernelRow.upper, *kernelColumn.upper) ||
      !hasOneLatch(*repeat.body, repeat.induction) ||
      !hasOneLatch(*row.body, row.induction) ||
      !hasOneLatch(*column.body, column.induction) ||
      !hasOneLatch(*kernelRow.body, kernelRow.induction) ||
      !hasOneLatch(*kernelColumn.body, kernelColumn.induction)) {
    return false;
  }

  std::unordered_map<std::string, MirExprPtr> definitions;
  const std::array<const MirStmt*, 6> definitionBlocks = {
      function.body.get(), repeat.body, row.body,
      column.body, kernelRow.body, kernelColumn.body};
  for (const MirStmt* block : definitionBlocks) {
    collectLocalDefinitions(*block, definitions);
  }
  for (const std::string* induction :
       {&repeat.induction, &row.induction, &column.induction,
        &kernelRow.induction, &kernelColumn.induction}) {
    definitions.erase(*induction);
  }
  MirExprPtr padding;
  for (const auto& item : definitions) {
    if (oddKernel(*kernelRow.upper, *item.second)) {
      padding = cloneMirExpr(*item.second);
      break;
    }
  }
  if (!padding) return false;

  const MirStmt* outputStore =
      findOutputStore(*column.body, arrays, row.induction, column.induction,
                      *column.upper, definitions);
  if (!outputStore || !outputStore->expr ||
      !outputStore->address) {
    return false;
  }
  const std::string* accumulator = scalarLoadName(outputStore->expr.get());
  if (!accumulator) return false;
  auto accumulatorDefinition = definitions.find(*accumulator);
  if (accumulatorDefinition == definitions.end() ||
      !isIntegerConstant(accumulatorDefinition->second.get(), 0)) {
    return false;
  }

  const MirStmt* conditional = findOnlyIf(*kernelColumn.body);
  if (!conditional || !conditional->condition || !conditional->thenStmt ||
      conditional->elseStmt) {
    return false;
  }
  std::vector<const MirStmt*> conditionalStores;
  collectStores(*conditional->thenStmt, conditionalStores);
  if (conditionalStores.size() != 1) return false;
  const MirStmt& update = *conditionalStores.front();

  MirExprPtr inputRow =
      coordinate(update.loc, row.induction, kernelRow.induction, *padding);
  MirExprPtr inputColumn =
      coordinate(update.loc, column.induction, kernelColumn.induction,
                 *padding);
  MirExprPtr inputIndex = binary(
      update.loc, "+",
      binary(update.loc, "*", cloneMirExpr(*inputRow),
             cloneMirExpr(*column.upper)),
      cloneMirExpr(*inputColumn));
  MirExprPtr kernelIndex =
      linearIndex(update.loc, kernelRow.induction, kernelColumn.induction,
                  *kernelRow.upper);

  std::size_t input = function.params.size();
  std::size_t kernel = function.params.size();
  for (std::size_t lhs : arrayParameters) {
    if (function.params[lhs].name == outputStore->address->name) continue;
    for (std::size_t rhs : arrayParameters) {
      if (lhs == rhs ||
          function.params[rhs].name == outputStore->address->name) {
        continue;
      }
      if (macMatches(update, *accumulator, function.params[lhs].name,
                     function.params[rhs].name, *inputIndex, *kernelIndex,
                     definitions)) {
        input = lhs;
        kernel = rhs;
        break;
      }
    }
    if (input != function.params.size()) break;
  }
  if (input == function.params.size() ||
      !provesBounds(*conditional->condition, *inputRow, *inputColumn,
                    *row.upper, *column.upper, definitions)) {
    return false;
  }

  std::size_t output = function.params.size();
  for (std::size_t index : arrayParameters) {
    if (function.params[index].name == outputStore->address->name) {
      output = index;
    }
  }
  std::vector<const MirStmt*> stores;
  collectStores(*function.body, stores);
  std::set<std::string> allowedScalars = {
      repeat.induction, row.induction, column.induction,
      kernelRow.induction, kernelColumn.induction, *accumulator};
  for (const MirStmt* store : stores) {
    if (!store->address) return false;
    if (store->address->indices.empty()) {
      if (!allowedScalars.count(store->address->name)) return false;
    } else if (store != outputStore) {
      return false;
    }
  }
  if (output == function.params.size() || input == output ||
      kernel == output) {
    return false;
  }

  result = {&function, input, output, kernel, cloneMirExpr(*row.upper),
            cloneMirExpr(*column.upper), cloneMirExpr(*kernelRow.upper),
            std::move(padding), cloneMirExpr(*repeat.upper)};
  return true;
}

const MirExpr* bareArrayArgument(const MirExpr& call, std::size_t parameter) {
  if (parameter >= call.operands.size()) return nullptr;
  const MirExpr* argument = call.operands[parameter].get();
  return argument && argument->kind == MirExprKind::Address &&
                 argument->address && argument->address->indices.empty()
             ? argument
             : nullptr;
}

bool callArgumentsPure(const MirExpr& call) {
  return std::all_of(call.operands.begin(), call.operands.end(),
                     [](const MirExprPtr& operand) {
                       return operand && !exprHasSideEffects(*operand);
                     });
}

std::string uniqueVersionName(const MirModule& module,
                              const std::string& base) {
  std::set<std::string> names;
  for (const MirFunction& function : module.functions) {
    names.insert(function.name);
  }
  for (std::size_t suffix = 0;; ++suffix) {
    std::string candidate =
        suffix == 0 ? base : base + "_" + std::to_string(suffix);
    if (!names.count(candidate)) return candidate;
  }
}

MirFunction makeVersion(const StencilSummary& summary,
                        const std::string& name) {
  MirFunction version;
  version.loc = summary.function->loc;
  version.name = name;
  version.returnType = Type::voidType();
  version.params = summary.function->params;
  version.metadata["stencil_vectorization"] =
      "zero-padded-square-i32-v1";
  version.body = std::make_unique<MirStmt>();
  version.body->kind = MirStmtKind::Block;
  version.body->loc = version.loc;

  MirStmtPtr stencil = std::make_unique<MirStmt>();
  stencil->kind = MirStmtKind::VectorMulAdd;
  stencil->loc = version.loc;
  auto baseAddress = [&](std::size_t parameter) {
    auto address = std::make_unique<MirAddress>();
    address->loc = version.loc;
    address->name = version.params[parameter].name;
    address->type = version.params[parameter].type;
    return address;
  };
  stencil->address = baseAddress(summary.outputParameter);
  stencil->sourceAddress = baseAddress(summary.inputParameter);
  stencil->coefficientAddress = baseAddress(summary.kernelParameter);
  stencil->expr = cloneMirExpr(*summary.rows);
  stencil->secondaryExpr = cloneMirExpr(*summary.columns);
  stencil->operands.push_back(cloneMirExpr(*summary.kernelSize));
  stencil->operands.push_back(cloneMirExpr(*summary.padding));
  stencil->operands.push_back(cloneMirExpr(*summary.repetitions));
  stencil->metadata["mode"] = "stencil2d-zero-pad-i32";
  stencil->metadata["stencil_proof"] =
      "canonical-affine-zero-padding-distinct-objects";
  version.body->statements.push_back(std::move(stencil));
  return version;
}

bool retargetCalls(
    MirStmt& statement,
    const std::unordered_map<std::string, StencilSummary>& summaries,
    const std::unordered_map<std::string, std::string>& versions) {
  bool changed = false;
  if (statement.kind == MirStmtKind::Eval && statement.expr &&
      statement.expr->kind == MirExprKind::Call &&
      statement.expr->type.isVoid()) {
    auto found = summaries.find(statement.expr->callee);
    if (found != summaries.end() && callArgumentsPure(*statement.expr)) {
      const StencilSummary& summary = found->second;
      const MirExpr* input =
          bareArrayArgument(*statement.expr, summary.inputParameter);
      const MirExpr* output =
          bareArrayArgument(*statement.expr, summary.outputParameter);
      const MirExpr* kernel =
          bareArrayArgument(*statement.expr, summary.kernelParameter);
      if (input && output && kernel &&
          input->address->name != output->address->name &&
          input->address->name != kernel->address->name &&
          output->address->name != kernel->address->name) {
        statement.expr->callee = versions.at(found->first);
        statement.expr->metadata["stencil_vectorization"] =
            "proven-distinct-complete-objects";
        changed = true;
      }
    }
  }
  if (statement.thenStmt) {
    changed |= retargetCalls(*statement.thenStmt, summaries, versions);
  }
  if (statement.elseStmt) {
    changed |= retargetCalls(*statement.elseStmt, summaries, versions);
  }
  if (statement.body) {
    changed |= retargetCalls(*statement.body, summaries, versions);
  }
  for (MirStmtPtr& child : statement.statements) {
    changed |= retargetCalls(*child, summaries, versions);
  }
  return changed;
}

class VectorizeStencilPass final : public MirPass {
 public:
  std::string name() const override { return "vectorize-stencil"; }

  bool run(MirModule& module) override {
    std::unordered_map<std::string, StencilSummary> summaries;
    for (MirFunction& function : module.functions) {
      StencilSummary summary;
      if (matchStencil(function, summary)) {
        summaries.emplace(function.name, std::move(summary));
      }
    }
    if (summaries.empty()) return false;

    std::unordered_map<std::string, std::string> versions;
    std::vector<MirFunction> generated;
    for (const auto& item : summaries) {
      std::string name =
          uniqueVersionName(module, "__macrohard_stencil_" + item.first);
      versions.emplace(item.first, name);
      generated.push_back(makeVersion(item.second, name));
    }
    bool changed = false;
    for (MirFunction& function : module.functions) {
      if (function.body) {
        changed |= retargetCalls(*function.body, summaries, versions);
      }
    }
    if (!changed) return false;
    for (MirFunction& function : generated) {
      module.functions.push_back(std::move(function));
    }
    module.metadata["stencil_vectorization"] =
        "interior-neon-border-scalar-v1";
    return true;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(VectorizeStencilPass)

}  // namespace mc::mir_detail

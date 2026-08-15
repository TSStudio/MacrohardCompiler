#include "cfg_lowering_internal.h"

#include <sstream>
#include <stdexcept>
#include <utility>

#include "cfg_lowering_utils.h"

namespace mc::cfg_detail {
namespace {

std::vector<std::pair<std::size_t, std::size_t>> zeroInitializationRanges(
    const MirDecl& decl) {
  auto found = decl.metadata.find("zero_init_ranges");
  if (found == decl.metadata.end()) {
    return {{0, elementCount(decl.type)}};
  }
  std::vector<std::pair<std::size_t, std::size_t>> result;
  std::istringstream input(found->second);
  std::string range;
  while (std::getline(input, range, ',')) {
    std::size_t separator = range.find(':');
    if (separator == std::string::npos) {
      throw std::runtime_error("invalid MIR zero initialization range");
    }
    std::size_t begin = static_cast<std::size_t>(
        std::stoull(range.substr(0, separator)));
    std::size_t end = static_cast<std::size_t>(
        std::stoull(range.substr(separator + 1)));
    if (begin >= end || end > elementCount(decl.type)) {
      throw std::runtime_error("out-of-bounds MIR zero initialization range");
    }
    result.emplace_back(begin, end);
  }
  return result;
}

}  // namespace

void FunctionLowerer::initializeArray(const Binding& binding, const MirDecl& decl) {
  if (decl.metadata.find("fully_initialized") == decl.metadata.end()) {
    owner_.requireMemset();
    for (const auto& [begin, end] : zeroInitializationRanges(decl)) {
      CfgValue pointer = binding.pointer;
      if (begin != 0) {
        pointer = elementPointer(binding, {{"i32", std::to_string(begin)}},
                                 decl.loc);
      }
      const std::size_t bytes =
          (end - begin) * byteSize(scalarTypeOf(decl.type));
      emitVoid("memset", "call void @llvm.memset.p0.i64(ptr " + pointer.name + ", i8 0, i64 " + std::to_string(bytes) + ", i1 false)",
               decl.loc);
      lastInstruction().operands = {pointer};
      lastInstruction().immediate = static_cast<std::int64_t>(bytes);
    }
  }
  std::vector<const MirExpr*> slots = initializerSlots(decl);
  Type elementType = scalarTypeOf(decl.type);
  std::string llvmElement = llvmValueType(elementType);
  for (std::size_t flat = 0; flat < slots.size(); ++flat) {
    if (slots[flat] == nullptr) continue;
    CfgValue value = castTo(lowerExpr(*slots[flat]), llvmElement, slots[flat]->loc);
    std::size_t remaining = flat;
    std::vector<CfgValue> indices(decl.type.dims.size());
    for (std::size_t i = decl.type.dims.size(); i-- > 0;) {
      std::size_t dim = static_cast<std::size_t>(decl.type.dims[i]);
      indices[i] = {"i32", std::to_string(remaining % dim)};
      remaining /= dim;
    }
    CfgValue pointer = elementPointer(binding, indices, slots[flat]->loc);
    emitVoid("store", "store " + llvmElement + " " + value.name + ", ptr " + pointer.name,
             slots[flat]->loc);
    lastInstruction().operands = {value, pointer};
  }
}

void FunctionLowerer::lowerLocal(const MirDecl& decl) {
  if (!decl.type.isArray()) {
      CfgValue initial = decl.init && decl.init->expr ? lowerExpr(*decl.init->expr)
                                                      : CfgValue{llvmValueType(decl.type), "undef"};
      initial = castTo(std::move(initial), llvmValueType(decl.type), decl.loc);
      Binding binding;
      binding.sourceName = decl.name;
      binding.type = decl.type;
      binding.storage = BindingStorage::ScalarSsa;
      binding.variable = nextVariable_++;
      int variable = binding.variable;
      bind(std::move(binding));
      writeVariable(variable, *current_, std::move(initial));
      return;
  }

  Binding binding;
  binding.sourceName = decl.name;
  binding.type = decl.type;
  binding.storage = BindingStorage::ArrayMemory;
  binding.pointer = {"ptr", freshValue()};
  CfgInstruction alloca;
  alloca.loc = decl.loc;
  alloca.result = binding.pointer.name;
  alloca.opcode = "alloca";
  alloca.llvmText = binding.pointer.name + " = alloca " + llvmObjectType(decl.type);
  alloca.resultValue = binding.pointer;
  alloca.objectType = decl.type;
  function_.entryPrologue.push_back(std::move(alloca));
  Binding initializationBinding = binding;
  if (decl.init) initializeArray(initializationBinding, decl);
  bind(std::move(binding));
}

void FunctionLowerer::lowerBlock(const MirStmt& stmt) {
  pushScope();
  for (const auto& child : stmt.statements) {
    if (!current_) break;
    lowerStmt(*child);
  }
  popScope();
}

void FunctionLowerer::lowerIf(const MirStmt& stmt) {
  CfgValue condition = toBoolean(lowerExpr(*stmt.condition), stmt.condition->loc);
  std::size_t thenBlock = createBlock("if.then");
  std::size_t joinBlock = createBlock("if.end");
  std::optional<std::size_t> elseBlock;
  if (stmt.elseStmt) elseBlock = createBlock("if.else");
  emitCondBranch(condition, thenBlock, elseBlock ? *elseBlock : joinBlock, stmt.loc);

  sealBlock(thenBlock);
  current_ = thenBlock;
  lowerStmt(*stmt.thenStmt);
  if (current_) emitBranch(joinBlock, stmt.loc);

  if (elseBlock) {
    sealBlock(*elseBlock);
    current_ = *elseBlock;
    lowerStmt(*stmt.elseStmt);
    if (current_) emitBranch(joinBlock, stmt.loc);
  }

  if (block(joinBlock).predecessors.empty()) {
    sealBlock(joinBlock);
    block(joinBlock).terminator.kind = CfgTerminatorKind::Unreachable;
    current_.reset();
  } else {
    sealBlock(joinBlock);
    current_ = joinBlock;
  }
}

void FunctionLowerer::lowerWhile(const MirStmt& stmt) {
  std::size_t header = createBlock("while.cond");
  std::size_t body = createBlock("while.body");
  std::size_t exit = createBlock("while.end");
  emitBranch(header, stmt.loc);

  current_ = header;
  CfgValue condition = toBoolean(lowerExpr(*stmt.condition), stmt.condition->loc);
  emitCondBranch(condition, body, exit, stmt.loc);

  sealBlock(body);
  current_ = body;
  loops_.push_back({exit, header});
  lowerStmt(*stmt.body);
  loops_.pop_back();
  if (current_) emitBranch(header, stmt.loc);

  sealBlock(header);
  sealBlock(exit);
  current_ = exit;
}

void FunctionLowerer::lowerStmt(const MirStmt& stmt) {
  switch (stmt.kind) {
    case MirStmtKind::Nop:
      return;
    case MirStmtKind::Local:
      lowerLocal(stmt.local);
      return;
    case MirStmtKind::Store: {
      if (!stmt.address || !stmt.expr) return;
      const Binding* binding = lookup(stmt.address->name);
      if (binding == nullptr) throw std::runtime_error("unknown MIR store address");
      CfgValue value = castTo(lowerExpr(*stmt.expr), llvmValueType(stmt.address->type),
                              stmt.expr->loc);
      if (binding->storage == BindingStorage::ScalarSsa && stmt.address->indices.empty()) {
        writeVariable(binding->variable, *current_, std::move(value));
      } else {
        AddressResult address = lowerAddress(*stmt.address);
        emitVoid("store", "store " + value.type + " " + value.name + ", ptr " + address.pointer.name,
                 stmt.loc);
        lastInstruction().operands = {value, address.pointer};
      }
      return;
    }
    case MirStmtKind::Eval:
      if (stmt.expr) lowerExpr(*stmt.expr);
      return;
    case MirStmtKind::VectorMulAdd:
      lowerVectorMulAdd(stmt);
      return;
    case MirStmtKind::VectorFill:
      lowerVectorFill(stmt);
      return;
    case MirStmtKind::VectorAxpy:
      lowerVectorAxpy(stmt);
      return;
    case MirStmtKind::VectorDivAdd:
      lowerVectorDivAdd(stmt);
      return;
    case MirStmtKind::ParallelFor:
      lowerParallelFor(stmt);
      return;
    case MirStmtKind::If:
      lowerIf(stmt);
      return;
    case MirStmtKind::While:
      lowerWhile(stmt);
      return;
    case MirStmtKind::Break:
      emitBranch(loops_.back().breakTarget, stmt.loc);
      return;
    case MirStmtKind::Continue:
      emitBranch(loops_.back().continueTarget, stmt.loc);
      return;
    case MirStmtKind::Return: {
      CfgValue value;
      if (stmt.expr) {
        value = castTo(lowerExpr(*stmt.expr), function_.returnType, stmt.loc);
      }
      emitReturn(std::move(value), stmt.loc);
      return;
    }
    case MirStmtKind::Block:
      lowerBlock(stmt);
      return;
  }
}

CfgFunction FunctionLowerer::run() {
  std::size_t entry = createBlock("entry");
  current_ = entry;
  sealBlock(entry);
  pushScope();

  for (std::size_t i = 0; i < mir_.params.size(); ++i) {
    const ParameterInfo& param = mir_.params[i];
    CfgValue argument{llvmParameterType(param.type), "%arg" + std::to_string(i)};
    function_.params.push_back({param.name, argument});
    Binding binding;
    binding.sourceName = param.name;
    binding.type = param.type;
    if (param.type.isArray()) {
      binding.storage = BindingStorage::ArrayMemory;
      binding.pointer = argument;
      binding.parameterArray = true;
    } else {
      binding.storage = BindingStorage::ScalarSsa;
      binding.variable = nextVariable_++;
      writeVariable(binding.variable, entry, argument);
    }
    bind(std::move(binding));
  }

  if (mir_.body) lowerStmt(*mir_.body);
  if (current_) {
    if (mir_.returnType.isVoid()) {
      emitReturn({}, mir_.loc);
    } else {
      emitReturn(zeroValue(mir_.returnType), mir_.loc);
    }
  }
  popScope();
  return std::move(function_);
}

}  // namespace mc::cfg_detail

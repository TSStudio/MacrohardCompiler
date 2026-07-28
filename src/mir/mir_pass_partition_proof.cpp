#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

using PartitionMap = std::unordered_map<std::string, std::size_t>;

bool partitionedAddress(const MirAddress& address,
                        const std::string& partition,
                        std::size_t expectedPosition) {
  if (expectedPosition >= address.indices.size()) return false;
  for (std::size_t index = 0; index < address.indices.size(); ++index) {
    if (index == expectedPosition) {
      if (!isLoadOf(address.indices[index].get(), partition)) return false;
    } else if (exprReadsName(address.indices[index].get(), partition)) {
      return false;
    }
  }
  return true;
}

bool recordSharedWrites(const MirStmt& statement,
                        const std::set<std::string>& privateNames,
                        const std::string& partition,
                        PartitionMap& positions) {
  if (statement.kind == MirStmtKind::Store && statement.address &&
      privateNames.find(statement.address->name) == privateNames.end()) {
    std::size_t position = statement.address->indices.size();
    for (std::size_t index = 0; index < statement.address->indices.size(); ++index) {
      if (isLoadOf(statement.address->indices[index].get(), partition)) {
        if (position != statement.address->indices.size()) return false;
        position = index;
      } else if (exprReadsName(statement.address->indices[index].get(), partition)) {
        return false;
      }
    }
    if (position == statement.address->indices.size()) return false;
    auto [entry, inserted] = positions.emplace(statement.address->name, position);
    if (!inserted && entry->second != position) return false;
  }

  if (statement.kind == MirStmtKind::ParallelFor ||
      statement.kind == MirStmtKind::VectorMulAdd ||
      statement.kind == MirStmtKind::VectorFill ||
      statement.kind == MirStmtKind::VectorAxpy ||
      statement.kind == MirStmtKind::VectorDivAdd) {
    return false;
  }
  if (statement.thenStmt &&
      !recordSharedWrites(*statement.thenStmt, privateNames, partition, positions)) {
    return false;
  }
  if (statement.elseStmt &&
      !recordSharedWrites(*statement.elseStmt, privateNames, partition, positions)) {
    return false;
  }
  if (statement.body &&
      !recordSharedWrites(*statement.body, privateNames, partition, positions)) {
    return false;
  }
  for (const MirStmtPtr& child : statement.statements) {
    if (!recordSharedWrites(*child, privateNames, partition, positions)) return false;
  }
  return true;
}

bool validateExprAccesses(
    const MirExpr* expression, const PartitionMap& positions,
    const std::set<std::string>& parameterArrays,
    const std::set<std::string>& distinctParameterPairs,
    const std::string& partition);

bool validateAddressAccesses(
    const MirAddress* address, const PartitionMap& positions,
    const std::set<std::string>& parameterArrays,
    const std::set<std::string>& distinctParameterPairs,
    const std::string& partition) {
  if (!address) return true;
  auto position = positions.find(address->name);
  if (position != positions.end() &&
      !partitionedAddress(*address, partition, position->second)) {
    return false;
  }
  for (const auto& write : positions) {
    const bool readIsParameter =
        parameterArrays.find(address->name) != parameterArrays.end();
    const bool writeIsParameter =
        parameterArrays.find(write.first) != parameterArrays.end();
    if (write.first != address->name &&
        (readIsParameter || writeIsParameter) &&
        distinctParameterPairs.find(
            parallelAliasPair(write.first, address->name)) ==
            distinctParameterPairs.end()) {
      return false;
    }
  }
  for (const MirExprPtr& index : address->indices) {
    if (!validateExprAccesses(index.get(), positions, parameterArrays,
                              distinctParameterPairs, partition)) {
      return false;
    }
  }
  return true;
}

bool validateExprAccesses(
    const MirExpr* expression, const PartitionMap& positions,
    const std::set<std::string>& parameterArrays,
    const std::set<std::string>& distinctParameterPairs,
    const std::string& partition) {
  if (!expression) return true;
  if (!validateAddressAccesses(expression->address.get(), positions,
                               parameterArrays, distinctParameterPairs,
                               partition)) {
    return false;
  }
  for (const MirExprPtr& operand : expression->operands) {
    if (!validateExprAccesses(operand.get(), positions, parameterArrays,
                              distinctParameterPairs, partition)) {
      return false;
    }
  }
  return true;
}

bool validateInitAccesses(
    const MirInit* init, const PartitionMap& positions,
    const std::set<std::string>& parameterArrays,
    const std::set<std::string>& distinctParameterPairs,
    const std::string& partition) {
  if (!init) return true;
  if (!validateExprAccesses(init->expr.get(), positions, parameterArrays,
                            distinctParameterPairs, partition)) {
    return false;
  }
  for (const MirInitPtr& child : init->children) {
    if (!validateInitAccesses(child.get(), positions, parameterArrays,
                              distinctParameterPairs, partition)) {
      return false;
    }
  }
  return true;
}

bool validateStmtAccesses(
    const MirStmt& statement, const PartitionMap& positions,
    const std::set<std::string>& parameterArrays,
    const std::set<std::string>& distinctParameterPairs,
    const std::string& partition) {
  if (!validateInitAccesses(statement.local.init.get(), positions,
                            parameterArrays, distinctParameterPairs, partition) ||
      !validateAddressAccesses(statement.address.get(), positions,
                               parameterArrays, distinctParameterPairs,
                               partition) ||
      !validateAddressAccesses(statement.sourceAddress.get(), positions,
                               parameterArrays, distinctParameterPairs,
                               partition) ||
      !validateAddressAccesses(statement.coefficientAddress.get(), positions,
                               parameterArrays, distinctParameterPairs,
                               partition) ||
      !validateExprAccesses(statement.expr.get(), positions, parameterArrays,
                            distinctParameterPairs, partition) ||
      !validateExprAccesses(statement.secondaryExpr.get(), positions,
                            parameterArrays, distinctParameterPairs, partition) ||
      !validateExprAccesses(statement.condition.get(), positions,
                            parameterArrays, distinctParameterPairs, partition)) {
    return false;
  }
  for (const MirExprPtr& operand : statement.operands) {
    if (!validateExprAccesses(operand.get(), positions, parameterArrays,
                              distinctParameterPairs, partition)) {
      return false;
    }
  }
  if (statement.thenStmt &&
      !validateStmtAccesses(*statement.thenStmt, positions, parameterArrays,
                            distinctParameterPairs, partition)) {
    return false;
  }
  if (statement.elseStmt &&
      !validateStmtAccesses(*statement.elseStmt, positions, parameterArrays,
                            distinctParameterPairs, partition)) {
    return false;
  }
  if (statement.body &&
      !validateStmtAccesses(*statement.body, positions, parameterArrays,
                            distinctParameterPairs, partition)) {
    return false;
  }
  for (const MirStmtPtr& child : statement.statements) {
    if (!validateStmtAccesses(*child, positions, parameterArrays,
                              distinctParameterPairs, partition)) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool provePartitionPreservingWorker(const MirFunction& worker,
                                    const std::string& partition,
                                    const std::set<std::string>& distinctParameterPairs) {
  if (!worker.body || partition.empty() || stmtHasCall(*worker.body)) return false;

  std::set<std::string> privateNames;
  std::set<std::string> parameterArrays;
  for (const ParameterInfo& parameter : worker.params) {
    if (parameter.type.isScalar()) privateNames.insert(parameter.name);
    if (parameter.type.isArray()) parameterArrays.insert(parameter.name);
  }
  collectDeclaredNames(*worker.body, privateNames);

  PartitionMap positions;
  if (!recordSharedWrites(*worker.body, privateNames, partition, positions) ||
      positions.empty()) {
    return false;
  }
  return validateStmtAccesses(*worker.body, positions, parameterArrays,
                              distinctParameterPairs, partition);
}

}  // namespace mc::mir_detail

#pragma once

#include "mir_pass_support.h"

namespace mc::mir_detail::modmul_detail {

struct StatementRef {
  const MirStmt* stmt = nullptr;
  std::size_t order = 0;
};

struct ModularMultiplyProof {
  std::string multiplicand;
  std::string multiplier;
  std::string modulus;
  std::size_t multiplicandIndex = 0;
  std::size_t multiplierIndex = 0;
  bool doublesMultiplicand = false;
  std::string proofKind;
};

std::vector<StatementRef> semanticStatements(const MirStmt& stmt);
const MirExpr* returnedExpr(const MirStmt* stmt);
bool isSemanticallyEmpty(const MirStmt* stmt);
bool matchLoadPairBinary(const MirExpr* expr, const std::string& op,
                         const std::string& lhsName,
                         const std::string& rhsName);
bool matchLowBitExpr(const MirExpr* expr, const std::string& value);
bool matchHalfExpr(const MirExpr* expr, const std::string& value);
bool matchDoubleExpr(const MirExpr* expr, const std::string& value);
bool classifyOddTest(const MirExpr* expr, const std::string& value,
                     bool& trueMeansOdd);
bool matchNonzeroTest(const MirExpr* expr, const std::string& value);
const MirExpr* assignedScalarExpr(const MirStmt& stmt, std::string& target);
bool collectIntegerLocals(
    const std::vector<StatementRef>& statements,
    const std::set<std::string>& parameters,
    std::unordered_map<std::string, std::size_t>& declarations);
bool isUninitializedLocal(const MirStmt& stmt);
std::size_t parameterIndex(const MirFunction& function,
                           const std::string& name);

bool proveRecursiveModularMultiply(const MirFunction& function,
                                   ModularMultiplyProof& proof);
bool proveIterativeModularMultiply(const MirFunction& function,
                                   ModularMultiplyProof& proof);

}  // namespace mc::mir_detail::modmul_detail

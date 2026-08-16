#pragma once

#include "mir_pass_support.h"

namespace mc::mir_detail::recurrence_detail {

enum class ArithmeticRecurrenceKind {
  ModularMultiplyRecursive,
  ModularMultiplyIterative,
  GcdReduction,
  ModularExponentiation,
  ChecksumReduction,
  PolynomialRollingHash,
  PowerOfTwoDivision,
  GuardedExactShift,
};

struct StatementRef {
  const MirStmt* stmt = nullptr;
  std::size_t order = 0;
};

struct ArithmeticRecurrenceProof {
  ArithmeticRecurrenceKind kind =
      ArithmeticRecurrenceKind::ChecksumReduction;
  const MirStmt* anchor = nullptr;
  std::map<std::string, std::string> stateRoles;
  std::map<std::string, std::size_t> parameterRoles;
  std::map<std::string, const MirExpr*> expressionRoles;
  std::map<std::string, std::string> facts;
  std::string transition;
  std::string measure;
  std::string invariant;
  std::string effectBoundary;
  std::string guardPolicy;
  std::string proofKind;

  const std::string* state(const std::string& role) const;
  std::size_t parameter(const std::string& role,
                        std::size_t missing) const;
  const MirExpr* expression(const std::string& role) const;
  bool fact(const std::string& name) const;
};

std::string recurrenceKindName(ArithmeticRecurrenceKind kind);
bool recordArithmeticRecurrenceProof(
    MirFunction& function, const ArithmeticRecurrenceProof& proof);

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

bool proveRecursiveModularMultiply(
    const MirFunction& function, ArithmeticRecurrenceProof& proof);
bool proveIterativeModularMultiply(
    const MirFunction& function, ArithmeticRecurrenceProof& proof);
bool provePowerOfTwoDivision(
    const MirStmt& loop, const std::vector<const MirStmt*>& prefix,
    ArithmeticRecurrenceProof& proof);
std::vector<ArithmeticRecurrenceProof> proveLoopArithmeticRecurrences(
    const MirFunction& function);
MirStmtPtr buildConstantAffineReductionClosedForm(
    const MirStmt& loop, const ArithmeticRecurrenceProof& proof);

}  // namespace mc::mir_detail::recurrence_detail

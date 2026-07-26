#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail::recurrence_detail {

const std::string* ArithmeticRecurrenceProof::state(
    const std::string& role) const {
  auto found = stateRoles.find(role);
  return found == stateRoles.end() ? nullptr : &found->second;
}

std::size_t ArithmeticRecurrenceProof::parameter(
    const std::string& role, std::size_t missing) const {
  auto found = parameterRoles.find(role);
  return found == parameterRoles.end() ? missing : found->second;
}

const MirExpr* ArithmeticRecurrenceProof::expression(
    const std::string& role) const {
  auto found = expressionRoles.find(role);
  return found == expressionRoles.end() ? nullptr : found->second;
}

bool ArithmeticRecurrenceProof::fact(const std::string& name) const {
  auto found = facts.find(name);
  return found != facts.end() && found->second == "true";
}

std::string recurrenceKindName(ArithmeticRecurrenceKind kind) {
  switch (kind) {
    case ArithmeticRecurrenceKind::ModularMultiplyRecursive:
      return "modular-multiply-recursive";
    case ArithmeticRecurrenceKind::ModularMultiplyIterative:
      return "modular-multiply-iterative";
    case ArithmeticRecurrenceKind::GcdReduction:
      return "gcd-reduction";
    case ArithmeticRecurrenceKind::ModularExponentiation:
      return "modular-exponentiation";
    case ArithmeticRecurrenceKind::ChecksumReduction:
      return "checksum-reduction";
    case ArithmeticRecurrenceKind::PolynomialRollingHash:
      return "polynomial-rolling-hash";
    case ArithmeticRecurrenceKind::PowerOfTwoDivision:
      return "power-of-two-division";
    case ArithmeticRecurrenceKind::GuardedExactShift:
      return "guarded-exact-shift";
  }
  return "unknown";
}

namespace {

void appendUnique(std::string& values, const std::string& value) {
  std::istringstream input(values);
  std::string item;
  while (std::getline(input, item, ',')) {
    if (item == value) return;
  }
  if (!values.empty()) values += ',';
  values += value;
}

}  // namespace

bool recordArithmeticRecurrenceProof(
    MirFunction& function, const ArithmeticRecurrenceProof& proof) {
  if (!proof.anchor || proof.proofKind.empty()) return false;
  MirStmt& anchor = *const_cast<MirStmt*>(proof.anchor);
  const std::string kind = recurrenceKindName(proof.kind);
  if (anchor.metadata["arithmetic_recurrence_kind"] == kind &&
      anchor.metadata["arithmetic_recurrence_proof"] == proof.proofKind) {
    return false;
  }

  anchor.metadata["arithmetic_recurrence_kind"] = kind;
  anchor.metadata["arithmetic_recurrence_proof"] = proof.proofKind;
  anchor.metadata["recurrence_transition"] = proof.transition;
  anchor.metadata["recurrence_measure"] = proof.measure;
  anchor.metadata["recurrence_invariant"] = proof.invariant;
  anchor.metadata["recurrence_effect_boundary"] = proof.effectBoundary;
  anchor.metadata["recurrence_guard_policy"] = proof.guardPolicy;
  for (const auto& role : proof.stateRoles) {
    anchor.metadata["recurrence_role_" + role.first] = role.second;
  }
  for (const auto& fact : proof.facts) {
    anchor.metadata["recurrence_fact_" + fact.first] = fact.second;
  }

  appendUnique(function.metadata["arithmetic_recurrence_kinds"], kind);
  function.metadata["arithmetic_recurrence_framework"] =
      "semantic-state-transition-v1";
  std::int64_t count =
      parseInt(function.metadata["arithmetic_recurrence_proof_count"]);
  function.metadata["arithmetic_recurrence_proof_count"] =
      std::to_string(count + 1);
  return true;
}

}  // namespace mc::mir_detail::recurrence_detail

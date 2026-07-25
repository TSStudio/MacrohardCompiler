#include "mir_pass_modular_multiply_internal.h"

namespace mc::mir_detail {

namespace {

using modmul_detail::ModularMultiplyProof;

bool proveModularMultiply(const MirFunction& function,
                          ModularMultiplyProof& proof) {
  if (!function.body || function.body->kind != MirStmtKind::Block ||
      function.returnType.scalar != ScalarKind::Int ||
      !function.returnType.isScalar() || function.params.size() < 2 ||
      function.metadata.count("modular_multiply_proof") != 0 ||
      std::any_of(function.params.begin(), function.params.end(),
                  [](const ParameterInfo& parameter) {
                    return !parameter.type.isScalar();
                  })) {
    return false;
  }
  return modmul_detail::proveRecursiveModularMultiply(function, proof) ||
         modmul_detail::proveIterativeModularMultiply(function, proof);
}

MirStmtPtr buildGuardedFastPath(const MirFunction& function,
                                const ModularMultiplyProof& proof) {
  SourceLocation loc = function.loc;
  auto fast = std::make_unique<MirExpr>();
  fast->kind = MirExprKind::WideMulMod;
  fast->loc = loc;
  fast->type = Type::intType();
  fast->operands.push_back(
      makeScalarLoad(loc, proof.multiplicand, Type::intType()));
  fast->operands.push_back(
      makeScalarLoad(loc, proof.multiplier, Type::intType()));
  fast->operands.push_back(
      makeScalarLoad(loc, proof.modulus, Type::intType()));
  auto fastReturn = std::make_unique<MirStmt>();
  fastReturn->kind = MirStmtKind::Return;
  fastReturn->loc = loc;
  fastReturn->expr = std::move(fast);

  std::vector<MirExprPtr> checks;
  checks.push_back(makeBinaryExpr(
      loc, ">=", makeScalarLoad(loc, proof.multiplicand, Type::intType()),
      makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, ">=", makeScalarLoad(loc, proof.multiplier, Type::intType()),
      makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, ">", makeScalarLoad(loc, proof.modulus, Type::intType()),
      makeIntConst(loc, 0)));
  checks.push_back(makeBinaryExpr(
      loc, "<=", makeScalarLoad(loc, proof.modulus, Type::intType()),
      makeIntConst(loc, 1073741824)));
  if (proof.doublesMultiplicand) {
    checks.push_back(makeBinaryExpr(
        loc, "<=", makeScalarLoad(loc, proof.multiplicand, Type::intType()),
        makeIntConst(loc, 1073741823)));
  } else {
    MirExprPtr modulusMinusOne =
        makeBinaryExpr(loc, "-",
                       makeScalarLoad(loc, proof.modulus, Type::intType()),
                       makeIntConst(loc, 1));
    checks.push_back(makeBinaryExpr(
        loc, "<=", makeScalarLoad(loc, proof.multiplicand, Type::intType()),
        makeBinaryExpr(loc, "-", makeIntConst(loc, 2147483647),
                       std::move(modulusMinusOne))));
  }

  MirStmtPtr guard = std::move(fastReturn);
  for (auto check = checks.rbegin(); check != checks.rend(); ++check) {
    auto nested = std::make_unique<MirStmt>();
    nested->kind = MirStmtKind::If;
    nested->loc = loc;
    nested->condition = std::move(*check);
    nested->thenStmt = std::move(guard);
    guard = std::move(nested);
  }
  guard->metadata["loop_idiom"] = "wide_modular_multiply";
  guard->metadata["proof_kind"] = proof.proofKind;
  return guard;
}

bool versionModularMultiplyIdiom(MirFunction& function) {
  ModularMultiplyProof proof;
  if (!proveModularMultiply(function, proof)) return false;

  function.body->statements.insert(function.body->statements.begin(),
                                   buildGuardedFastPath(function, proof));
  function.metadata["loop_idiom"] = "modular_multiply_versioned";
  function.metadata["modular_multiply_proof"] =
      proof.proofKind + "_with_runtime_overflow_guard";
  function.metadata["modular_multiplicand_index"] =
      std::to_string(proof.multiplicandIndex);
  function.metadata["modular_multiplier_index"] =
      std::to_string(proof.multiplierIndex);
  function.metadata["modular_modulus"] = proof.modulus;
  return true;
}

class ModularMultiplyIdiomPass final : public MirPass {
 public:
  std::string name() const override { return "modular-multiply-idiom"; }

  bool run(MirModule& module) override {
    bool changed = false;
    for (MirFunction& function : module.functions) {
      changed |= versionModularMultiplyIdiom(function);
    }
    return changed;
  }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(ModularMultiplyIdiomPass)

}  // namespace mc::mir_detail

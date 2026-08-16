#include "mir_pass_arithmetic_recurrence_internal.h"

namespace mc::mir_detail {

namespace {

using recurrence_detail::ArithmeticRecurrenceProof;

bool proveModularMultiply(const MirFunction& function,
                          ArithmeticRecurrenceProof& proof) {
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
    return recurrence_detail::proveRecursiveModularMultiply(function, proof) ||
           recurrence_detail::proveIterativeModularMultiply(function, proof);
}

MirStmtPtr buildGuardedFastPath(const MirFunction& function,
                                const ArithmeticRecurrenceProof& proof) {
    const std::string* multiplicand = proof.state("multiplicand");
    const std::string* multiplier = proof.state("multiplier");
    const std::string* modulus = proof.state("modulus");
    if (!multiplicand || !multiplier || !modulus) return nullptr;
    SourceLocation loc = function.loc;
    auto fast = std::make_unique<MirExpr>();
    fast->kind = MirExprKind::WideMulMod;
    fast->loc = loc;
    fast->type = Type::intType();
    fast->operands.push_back(
        makeScalarLoad(loc, *multiplicand, Type::intType()));
    fast->operands.push_back(
        makeScalarLoad(loc, *multiplier, Type::intType()));
    fast->operands.push_back(
        makeScalarLoad(loc, *modulus, Type::intType()));
    auto fastReturn = std::make_unique<MirStmt>();
    fastReturn->kind = MirStmtKind::Return;
    fastReturn->loc = loc;
    fastReturn->expr = std::move(fast);

    std::vector<MirExprPtr> checks;
    checks.push_back(makeBinaryExpr(
        loc, ">=", makeScalarLoad(loc, *multiplier, Type::intType()),
        makeIntConst(loc, 0)));
    checks.push_back(makeBinaryExpr(
        loc, ">", makeScalarLoad(loc, *modulus, Type::intType()),
        makeIntConst(loc, 0)));
    checks.push_back(makeBinaryExpr(
        loc, "<=", makeScalarLoad(loc, *modulus, Type::intType()),
        makeIntConst(loc, std::int64_t{1} << 30)));

    MirExprPtr lowerBound;
    MirExprPtr upperBound;
    if (proof.fact("doubles_multiplicand")) {
        lowerBound = makeIntConst(loc, -(std::int64_t{1} << 30));
        upperBound = makeIntConst(loc, (std::int64_t{1} << 30) - 1);
    } else {
        lowerBound = makeBinaryExpr(
            loc, "+",
            makeIntConst(loc, std::numeric_limits<std::int32_t>::min()),
            makeBinaryExpr(
                loc, "-", makeScalarLoad(loc, *modulus, Type::intType()),
                makeIntConst(loc, 1)));
        upperBound = makeBinaryExpr(
            loc, "+",
            makeBinaryExpr(
                loc, "-",
                makeIntConst(loc, std::numeric_limits<std::int32_t>::max()),
                makeScalarLoad(loc, *modulus, Type::intType())),
            makeIntConst(loc, 1));
    }
    checks.push_back(makeBinaryExpr(
        loc, ">=", makeScalarLoad(loc, *multiplicand, Type::intType()),
        std::move(lowerBound)));
    checks.push_back(makeBinaryExpr(
        loc, "<=", makeScalarLoad(loc, *multiplicand, Type::intType()),
        std::move(upperBound)));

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
    ArithmeticRecurrenceProof proof;
    if (!proveModularMultiply(function, proof)) return false;

    MirStmtPtr fastPath = buildGuardedFastPath(function, proof);
    if (!fastPath) return false;
    recurrence_detail::recordArithmeticRecurrenceProof(function, proof);
    function.body->statements.insert(function.body->statements.begin(),
                                     std::move(fastPath));
    function.metadata["loop_idiom"] = "modular_multiply_versioned";
    function.metadata["modular_multiply_proof"] =
        proof.proofKind + "_with_runtime_overflow_guard";
    function.metadata["modular_multiplicand_index"] =
        std::to_string(proof.parameter("multiplicand", function.params.size()));
    function.metadata["modular_multiplier_index"] =
        std::to_string(proof.parameter("multiplier", function.params.size()));
    function.metadata["modular_modulus"] = *proof.state("modulus");
    function.metadata["modular_doubles_multiplicand"] =
        proof.fact("doubles_multiplicand") ? "true" : "false";
    if (proof.fact("negative_multiplier_returns_zero")) {
        function.metadata["modular_negative_multiplier_result"] = "zero";
    }
    return true;
}

class ArithmeticRecurrencePass final : public MirPass {
public:
    std::string name() const override { return "arithmetic-recurrence"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            for (const ArithmeticRecurrenceProof& proof :
                 recurrence_detail::proveLoopArithmeticRecurrences(function)) {
                changed |=
                    recurrence_detail::recordArithmeticRecurrenceProof(function, proof);
            }
            changed |= versionModularMultiplyIdiom(function);
        }
        return changed;
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(ArithmeticRecurrencePass)

}  // namespace mc::mir_detail

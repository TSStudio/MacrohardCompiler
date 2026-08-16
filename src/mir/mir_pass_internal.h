#pragma once

#include "mir_passes.h"

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace mc::mir_detail {

struct ParallelAccess {
    const MirAddress* address = nullptr;
    bool write = false;
    const MirStmt* operation = nullptr;
};

struct ParallelScalarUse {
    std::set<std::string> reads;
    std::set<std::string> writes;
    std::unordered_map<std::string, std::string> reductions;
    std::unordered_map<std::string, std::int64_t> reductionModuli;
    std::unordered_map<std::string, bool> nonnegativeModularContribution;
    std::unordered_map<std::string, std::size_t> storeCounts;
    std::unordered_map<std::string, std::size_t> reductionCounts;
    bool invalidReduction = false;
};

bool isScalarConst(const MirExpr& expr);
bool isFloatType(const Type& type);
std::int64_t parseInt(const std::string& text);
double parseFloat(const std::string& text);
double numericValue(const MirExpr& expr);
std::int64_t intValue(const MirExpr& expr);
std::string formatFloat(double value);
MirExprPtr makeConst(SourceLocation loc, Type type, const std::string& value);
MirExprPtr makeIntConst(SourceLocation loc, std::int64_t value);
MirExprPtr makeInt64Const(SourceLocation loc, std::int64_t value);
MirExprPtr makeCastExpr(SourceLocation loc, const std::string& op, Type type,
                        MirExprPtr operand);
MirExprPtr makeTypedConst(SourceLocation loc, const Type& type, double value);
bool isZero(const MirExpr& expr);
bool isOne(const MirExpr& expr);
bool constBool(const MirExpr& expr, bool& out);
bool addressHasSideEffects(const MirAddress& address);
bool exprHasSideEffects(const MirExpr& expr);
bool initHasSideEffects(const MirInit& init);
bool stmtTerminates(const MirStmt& stmt);
void collectAddressReads(const MirAddress& address, std::set<std::string>& reads);
void collectExprReads(const MirExpr& expr, std::set<std::string>& reads);
void collectInitReads(const MirInit& init, std::set<std::string>& reads);
void collectStmtReadsWrites(const MirStmt& stmt, std::set<std::string>& reads,
                            std::set<std::string>& writes);
void collectTransparentStatements(MirStmt& stmt,
                                  std::vector<MirStmt*>& statements);
void collectTransparentStatements(
    const MirStmt& stmt, std::vector<const MirStmt*>& statements);
bool exprHasCall(const MirExpr& expr);
bool initHasCall(const MirInit& init);
bool stmtHasCall(const MirStmt& stmt);
void collectCallExpressions(const MirStmt& stmt,
                            std::vector<const MirExpr*>& calls);
bool stmtCallsOnlyPureScalarFunctions(
    const MirStmt& stmt,
    const std::unordered_map<std::string, bool>& pureFunctions);
bool stmtHasBreakOrContinue(const MirStmt& stmt);
bool stmtHasEscapingLoopControl(const MirStmt& stmt, int nestedLoops = 0);
bool stmtStoresScalarName(const MirStmt& stmt, const std::string& name);
std::string exprSummary(const MirExpr& expr);
bool foldExpr(MirExprPtr& expr);
bool foldInit(MirInit& init);
bool foldStmt(MirStmt& stmt);
std::size_t expressionCost(const MirExpr& expr);
const std::string* scalarLoadName(const MirExpr* expr);
MirExprPtr makeBinaryExpr(SourceLocation loc, const std::string& op, MirExprPtr lhs,
                          MirExprPtr rhs);
MirExprPtr makeScalarLoad(SourceLocation loc, const std::string& name, const Type& type);
MirStmtPtr makeScalarStore(SourceLocation loc, const std::string& name, const Type& type,
                           MirExprPtr value);
void collectDeclaredNames(const MirStmt& stmt, std::set<std::string>& names);
bool isIntegerConstant(const MirExpr* expr, std::int64_t value);
bool matchLoadConstBinary(const MirExpr* expr, const std::string& op,
                          const std::string& name, std::int64_t constant);
bool matchCommutativeLoadConstBinary(const MirExpr* expr, const std::string& op,
                                     const std::string& name, std::int64_t constant);
bool matchScalarStore(const MirStmt* stmt, const std::string& name,
                      const std::string& op, const std::string& input,
                      std::int64_t constant);

std::int64_t memoTableSizeForArity(std::size_t parameterCount);
void collectMemoCallsStmt(const MirStmt& stmt, const std::string& callee,
                          std::vector<const MirExpr*>& calls, bool& onlyCallee);
bool memoPureStmt(const MirStmt& stmt, const std::string& functionName,
                  const std::set<std::string>& writableNames);
bool matchesStrictParameterDecrease(const MirExpr& expr,
                                    const std::string& parameter);
bool matchesNonincreasingParameter(const MirExpr& expr,
                                   const std::string& parameter);
bool memoizeRecursiveFunction(MirModule& module, MirFunction& function,
                              const std::vector<const MirExpr*>& recursiveCalls,
                              std::int64_t tableSize);

bool validateTailInlineStmt(const MirStmt& stmt, const std::string& functionName,
                            bool& hasSelfCall, std::size_t& statementCount);
void renameTailInlineStmt(
    MirStmt& stmt, const std::unordered_map<std::string, std::string>& names);
MirStmtPtr makeInitializedScalarLocal(SourceLocation loc, const std::string& name,
                                      const Type& type, MirExprPtr value);
void rewriteTailInlineReturns(MirStmtPtr& stmt, const MirFunction& function,
                              const std::vector<std::string>& parameters,
                              const std::string& result, std::size_t& temporary);
const MirExpr* returnedExpr(const MirStmt* stmt);
bool isScalarAddressOf(const MirAddress* address, const std::string& name);
bool isLoadOf(const MirExpr* expr, const std::string& name);
bool matchStepExpr(const MirExpr* expr, const std::string& iv, std::string& step);
bool exprReadsName(const MirExpr* expr, const std::string& name);
bool matchPositiveModularStep(const MirStmt& stmt, std::string& accumulator,
                              std::int64_t& increment, std::int64_t& modulus);
bool matchSplitPositiveModularStep(const MirStmt& addition,
                                   const MirStmt& reduction,
                                   std::string& accumulator,
                                   std::int64_t& increment,
                                   std::int64_t& modulus);
bool matchLoopCondition(const MirExpr* expr, const std::string& iv,
                        std::string& op, std::string& bound);
bool hoistLoopLocalsInBlock(MirStmt& block);
void collectFunctionLocalNames(const MirStmt& stmt, std::set<std::string>& names);
std::unordered_map<std::string, bool> analyzePureScalarFunctions(
    const MirModule& module);
bool extractInvariantPureCall(
    MirExprPtr& expr, const std::set<std::string>& loopWrites,
    const std::unordered_map<std::string, bool>& pureFunctions,
    const std::string& tempName, MirExprPtr& extracted);
bool sameVectorAddress(const MirAddress& lhs, const MirAddress& rhs);
bool sameVectorExpr(const MirExpr& lhs, const MirExpr& rhs);
const MirAddress* loadedVectorAddress(const MirExpr* expr);
bool continuousVectorAddress(const MirAddress& address,
                             const std::string& induction);
std::unique_ptr<MirAddress> vectorBaseAddress(const MirAddress& address);
bool matchCanonicalVectorLoop(MirStmtPtr& loop, std::string& induction,
                              MirStmt*& store, MirExpr*& upper);
bool addressHasTwoScalarIndices(const MirAddress& address,
                                const std::string& first,
                                const std::string& second);
bool parseExactInt(const std::string& text, std::int64_t& value);
std::size_t statementCost(const MirStmt& stmt);
std::size_t scalarStoreCount(const MirStmt& stmt, const std::string& name);
MirExprPtr substituteExpr(
    const MirExpr& expr,
    const std::unordered_map<std::string, MirExprPtr>& args);
void substituteScalarExpressions(
    MirStmt& stmt,
    const std::unordered_map<std::string, MirExprPtr>& replacements);
void analyzePrivateAssignments(const MirStmt& stmt,
                               std::set<std::string>& assigned,
                               std::set<std::string>& exposed);
void collectParallelScalars(const MirStmt& stmt, ParallelScalarUse& scalars);
void collectParallelExprAccesses(const MirExpr& expr,
                                 std::vector<ParallelAccess>& accesses);
bool collectParallelStmtAccesses(const MirStmt& stmt,
                                 std::vector<ParallelAccess>& accesses);
bool affineInductionIndex(const MirExpr& expr, const std::string& induction,
                          std::int64_t& coefficient, std::int64_t& offset);
std::string parallelAliasPair(std::string lhs, std::string rhs);
std::unordered_map<std::string, std::set<std::string>>
computeDistinctArrayParameterPairs(const MirModule& module);
void collectLocalArrayObjects(const MirStmt& stmt,
                              std::set<std::string>& objects);
bool canonicalZeroBasedUnitLoop(const MirStmt& loop, std::string& induction);
bool scalarZeroDefinition(const MirStmt& stmt, const std::string& name);
bool vectorizeAxisSwapConditionalDots(
    MirStmt& stmt, const std::unordered_map<std::string, Type>& globalTypes,
    bool allowRowKernel);
bool markParallelStmt(
    MirStmt& stmt, const std::set<std::string>& parameterArrays,
    const std::set<std::string>& globalArrays,
    const std::set<std::string>& distinctParameterPairs,
    const std::unordered_map<std::string, bool>& pureFunctions);
bool interchangeRowRecurrences(MirStmt& stmt,
                               const std::set<std::string>& distinctPairs,
                               const std::set<std::string>& concreteArrays);
bool stmtContainsLoop(const MirStmt& stmt);
MirStmtPtr makePartialUnrollGuard(const MirStmt& loop);
std::unique_ptr<MirAddress> substituteAddress(
    const MirAddress& address,
    const std::unordered_map<std::string, MirExprPtr>& args);
void collectFunctionTypes(const MirStmt& stmt,
                          std::unordered_map<std::string, Type>& types);
MirStmtPtr makeUninitializedLocal(SourceLocation loc, const std::string& name,
                                  const Type& type);
bool outlineParallelLoop(
    MirStmtPtr& loop, MirFunction& function,
    const std::unordered_map<std::string, Type>& types,
    const std::set<std::string>& globals,
    const std::set<std::string>& liveAfter,
    std::vector<MirFunction>& workers, std::size_t& nextWorker);
bool outlineParallelChildren(
    MirStmtPtr& stmt, MirFunction& function,
    const std::unordered_map<std::string, Type>& types,
    const std::set<std::string>& globals,
    const std::set<std::string>& inheritedLiveAfter,
    std::vector<MirFunction>& workers, std::size_t& nextWorker);
MirStmt* lastStmtInBody(MirStmt* body);
void guardModularReductionStores(MirStmtPtr& stmt,
                                 const std::string& reduction,
                                 std::int64_t modulus,
                                 std::set<std::string>& usedNames,
                                 std::size_t& nextTemporary,
                                 bool useConditionalSubtract);
bool strengthReduceSignedModularStores(MirStmtPtr& stmt,
                                       const std::string& reduction,
                                       std::int64_t modulus,
                                       const std::unordered_map<std::string, bool>&
                                           pureFunctions,
                                       std::set<std::string>& usedNames,
                                       std::size_t& nextTemporary);
bool strengthReduceSignedModularReductions(
    MirStmtPtr& stmt,
    const std::unordered_map<std::string, bool>& pureFunctions,
    std::set<std::string>& usedNames,
    std::size_t& nextTemporary);
bool strengthReduceBoundedRemainders(MirStmtPtr& stmt,
                                     std::set<std::string>& usedNames,
                                     std::size_t& nextTemporary);
MirExprPtr makeCapturedValue(SourceLocation loc, const ParameterInfo& capture);
void collectParallelNamesExpr(const MirExpr* expr,
                              std::set<std::string>& names);
void collectParallelNamesStmt(const MirStmt& stmt,
                              std::set<std::string>& names);
std::set<std::string> splitParallelNames(const std::string& text);
std::int64_t parallelTripThreshold(const MirStmt& loop);
bool proveGuardedRecurrencePath(const MirStmt& stateLoopBody,
                                const MirStmt& targetGuard,
                                const std::string& shiftedValue,
                                std::int64_t divisor);
bool provePartitionPreservingWorker(const MirFunction& worker,
                                    const std::string& partition,
                                    const std::set<std::string>& distinctParameterPairs);
bool simplifyNonnegativeInductionSelects(MirStmtPtr& statement,
                                         const std::string& induction);
std::vector<std::string> passRegistry();
std::vector<std::string> optimizedPassSchedule();
std::unique_ptr<MirPass> makePass(const std::string& name);
std::set<std::string> presetPasses(int level);

#define MC_DECLARE_MIR_PASS_FACTORY(Pass) std::unique_ptr<MirPass> create##Pass()

MC_DECLARE_MIR_PASS_FACTORY(ConstFoldPass);
MC_DECLARE_MIR_PASS_FACTORY(AlgebraicSimplifyPass);
MC_DECLARE_MIR_PASS_FACTORY(ConstPropPass);
MC_DECLARE_MIR_PASS_FACTORY(CfSimplifyPass);
MC_DECLARE_MIR_PASS_FACTORY(DcePass);
MC_DECLARE_MIR_PASS_FACTORY(DeadGlobalStorePass);
MC_DECLARE_MIR_PASS_FACTORY(LocalizeEntryGlobalsPass);
MC_DECLARE_MIR_PASS_FACTORY(LocalArrayInitPass);
MC_DECLARE_MIR_PASS_FACTORY(RecursiveBaseInlinePass);
MC_DECLARE_MIR_PASS_FACTORY(InlineSimplePass);
MC_DECLARE_MIR_PASS_FACTORY(ExactDivisibilityPass);
MC_DECLARE_MIR_PASS_FACTORY(BitwiseLoopIdiomPass);
MC_DECLARE_MIR_PASS_FACTORY(WrappingAffinePass);
MC_DECLARE_MIR_PASS_FACTORY(AffineStateCachePass);
MC_DECLARE_MIR_PASS_FACTORY(AffineCacheFastpathPass);
MC_DECLARE_MIR_PASS_FACTORY(RepresentativeAggregateForwardingPass);
MC_DECLARE_MIR_PASS_FACTORY(AffineAggregatePropagationPass);
MC_DECLARE_MIR_PASS_FACTORY(ClosedContainerRepartitionPass);
MC_DECLARE_MIR_PASS_FACTORY(DemandDrivenAffineReplayPass);
MC_DECLARE_MIR_PASS_FACTORY(MemoizePureRecursionPass);
MC_DECLARE_MIR_PASS_FACTORY(TailRecursionPass);
MC_DECLARE_MIR_PASS_FACTORY(GuardedRecurrenceBatchingPass);
MC_DECLARE_MIR_PASS_FACTORY(InlineTailRecursivePass);
MC_DECLARE_MIR_PASS_FACTORY(NonzeroPropPass);
MC_DECLARE_MIR_PASS_FACTORY(ArithmeticRecurrencePass);
MC_DECLARE_MIR_PASS_FACTORY(ArithmeticRecurrenceCollapsePass);
MC_DECLARE_MIR_PASS_FACTORY(PiecewiseAffineFloorSumPass);
MC_DECLARE_MIR_PASS_FACTORY(NonnegativeRangePropPass);
MC_DECLARE_MIR_PASS_FACTORY(IntegerRangePropPass);
MC_DECLARE_MIR_PASS_FACTORY(InlineModularMultiplyFastPathPass);
MC_DECLARE_MIR_PASS_FACTORY(ArrayRegionRangePropPass);
MC_DECLARE_MIR_PASS_FACTORY(DivideConquerModularDomainPass);
MC_DECLARE_MIR_PASS_FACTORY(BoundedRemainderReducePass);
MC_DECLARE_MIR_PASS_FACTORY(RecursiveModularRangePass);
MC_DECLARE_MIR_PASS_FACTORY(StageRecurrenceCachePass);
MC_DECLARE_MIR_PASS_FACTORY(PartitionableRecurrencePass);
MC_DECLARE_MIR_PASS_FACTORY(RepeatReductionPass);
MC_DECLARE_MIR_PASS_FACTORY(RepeatModularAddPass);
MC_DECLARE_MIR_PASS_FACTORY(LoopCanonPass);
MC_DECLARE_MIR_PASS_FACTORY(PiecewiseLoopPartitionPass);
MC_DECLARE_MIR_PASS_FACTORY(LoopGuardClampPass);
MC_DECLARE_MIR_PASS_FACTORY(FixedPointLoopCollapsePass);
MC_DECLARE_MIR_PASS_FACTORY(LoopUnrollPass);
MC_DECLARE_MIR_PASS_FACTORY(StaticTableInitPass);
MC_DECLARE_MIR_PASS_FACTORY(LexicographicWavefrontPass);
MC_DECLARE_MIR_PASS_FACTORY(LexicographicSweepForwardPass);
MC_DECLARE_MIR_PASS_FACTORY(AffineArrayContractionPass);
MC_DECLARE_MIR_PASS_FACTORY(PureCallCsePass);
MC_DECLARE_MIR_PASS_FACTORY(PureCallLicmPass);
MC_DECLARE_MIR_PASS_FACTORY(LicmLitePass);
MC_DECLARE_MIR_PASS_FACTORY(CopyStoreBackPass);
MC_DECLARE_MIR_PASS_FACTORY(AxisSwappedShadowPass);
MC_DECLARE_MIR_PASS_FACTORY(MemoryCellPromotionPass);
MC_DECLARE_MIR_PASS_FACTORY(LoopInvariantCellPromotionPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeMulAddPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeAffinePass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeAxpyPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeDotReductionPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeCopyPass);
MC_DECLARE_MIR_PASS_FACTORY(FixedVectorUpdatePass);
MC_DECLARE_MIR_PASS_FACTORY(VectorLaneSimplifyPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeStencilPass);
MC_DECLARE_MIR_PASS_FACTORY(RowUpdateInterchangePass);
MC_DECLARE_MIR_PASS_FACTORY(TriangularFrontierPass);
MC_DECLARE_MIR_PASS_FACTORY(IntervalDpWavefrontPass);
MC_DECLARE_MIR_PASS_FACTORY(PartitionedRowUpdatePass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeDivAddPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizeFillPass);
MC_DECLARE_MIR_PASS_FACTORY(OrderedRecurrenceUnrollPass);
MC_DECLARE_MIR_PASS_FACTORY(PartialUnrollPass);
MC_DECLARE_MIR_PASS_FACTORY(UnrollAndJamPass);
MC_DECLARE_MIR_PASS_FACTORY(RowRecurrenceInterchangePass);
MC_DECLARE_MIR_PASS_FACTORY(AnnihilatorRecurrenceSkipPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorNoAliasPropagationPass);
MC_DECLARE_MIR_PASS_FACTORY(AxisSwapConditionalDotPass);
MC_DECLARE_MIR_PASS_FACTORY(AxisSwapConditionalRowPass);
MC_DECLARE_MIR_PASS_FACTORY(SymmetricContractionPass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelMarkPass);
MC_DECLARE_MIR_PASS_FACTORY(ModularAddStrengthReducePass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelCyclicSchedulePass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelModularVersioningPass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelOrderedMapPass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelOutlinePass);
MC_DECLARE_MIR_PASS_FACTORY(PersistentParallelFusionPass);
MC_DECLARE_MIR_PASS_FACTORY(PartitionedParallelFusionPass);
MC_DECLARE_MIR_PASS_FACTORY(PartitionedRowRecurrenceBlockPass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelWorkerUnrollPass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelReductionUnrollPass);
MC_DECLARE_MIR_PASS_FACTORY(VectorizePureMapReductionPass);
MC_DECLARE_MIR_PASS_FACTORY(ParallelRowInterchangePass);

#undef MC_DECLARE_MIR_PASS_FACTORY

}  // namespace mc::mir_detail

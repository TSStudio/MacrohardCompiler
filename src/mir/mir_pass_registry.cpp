#include "mir_pass_support.h"

namespace mc::mir_detail {

std::vector<std::string> passRegistry() {
    return {"affine-state-cache",
            "affine-cache-fastpath",
            "representative-aggregate-forwarding",
            "affine-aggregate-propagation",
            "closed-container-repartition",
            "demand-driven-affine-replay",
            "memoize-pure-recursion",
            "repeat-reduction", "repeat-modular-add",
            "bitwise-loop-idiom",
            "arithmetic-recurrence", "arithmetic-recurrence-collapse",
            "piecewise-affine-floor-sum",
            "modular-multiply-idiom",
            "integer-range-prop",
            "nonnegative-range-prop",
            "inline-modular-multiply-fastpath",
            "array-region-range-prop",
            "divide-conquer-modular-domain",
            "bounded-remainder-reduce",
            "recursive-modular-range",
            "stage-recurrence-cache",
            "partitionable-recurrence",
            "inline-tail-recursive", "recursive-base-inline",
            "pure-call-cse", "nonzero-prop", "exact-divisibility",
            "tail-recursion",
            "guarded-recurrence-batching",
            "inline-simple",
            "wrap-affine",
            "const-fold", "algebraic-simplify", "const-prop",
            "cf-simplify", "dce", "dead-global-store",
            "localize-entry-globals",
            "local-array-init",
            "copy-store-back",
            "axis-swapped-shadow",
            "loop-canon", "loop-guard-clamp", "static-table-init",
            "piecewise-loop-partition",
            "fixed-point-loop-collapse", "pure-call-licm",
            "licm-lite",
            "lexicographic-wavefront",
            "lexicographic-sweep-forward",
            "affine-array-contraction",
            "loop-unroll", "memory-cell-promote",
            "loop-invariant-cell-promote",
            "triangular-frontier", "interval-dp-wavefront",
            "row-update-interchange",
            "vectorize-muladd", "vectorize-axpy",
            "vectorize-dot-reduction", "vectorize-copy", "vectorize-stencil",
            "vectorize-fixed-update",
            "vector-lane-simplify",
            "vectorize-affine",
            "vectorize-divadd",
            "vectorize-fill", "row-recurrence-interchange",
            "annihilator-recurrence-skip",
            "vector-noalias-propagation",
            "axis-swap-conditional-row",
            "axis-swap-conditional-dot",
            "symmetric-contraction",
            "unroll-and-jam", "ordered-recurrence-unroll",
            "partial-unroll",
            "parallel-mark", "parallel-modular-versioning",
            "modular-add-strength-reduce",
            "parallel-ordered-map",
            "parallel-cyclic-schedule",
            "parallel-outline", "partitioned-row-update",
            "persistent-parallel-fusion",
            "partitioned-parallel-fusion",
            "parallel-worker-unroll", "parallel-reduction-unroll",
            "vectorize-pure-map-reduction",
            "parallel-row-interchange", "partitioned-row-recurrence-block"};
}

void appendScalarCleanup(std::vector<std::string>& schedule) {
    schedule.insert(schedule.end(), {"const-fold", "algebraic-simplify",
                                     "const-prop", "const-fold",
                                     "algebraic-simplify", "cf-simplify", "dce"});
}

std::vector<std::string> optimizedPassSchedule() {
    std::vector<std::string> schedule = {
        "affine-state-cache",
        "representative-aggregate-forwarding",
        "closed-container-repartition",
        "memoize-pure-recursion",
        "repeat-reduction", "repeat-modular-add",
        "bitwise-loop-idiom",
        "arithmetic-recurrence", "integer-range-prop",
        "inline-modular-multiply-fastpath",
        "array-region-range-prop",
        "bounded-remainder-reduce",
        "inline-tail-recursive", "pure-call-cse",
        "recursive-base-inline",
        "pure-call-cse", "nonzero-prop", "exact-divisibility",
        "tail-recursion",
        "guarded-recurrence-batching",
        "inline-simple",
        "wrap-affine",
        "loop-canon",
        "integer-range-prop",
        "piecewise-affine-floor-sum"};

    // Scalar propagation and simplification expose work for each other. Three bounded rounds
    // approach a fixed point without making compile time depend on arbitrary source convergence.
    for (int round = 0; round < 3; ++round) appendScalarCleanup(schedule);

    schedule.insert(schedule.end(), {"copy-store-back", "dead-global-store",
                                     "localize-entry-globals",
                                     "const-fold", "algebraic-simplify",
                                     "dce", "loop-canon",
                                     "local-array-init",
                                     "recursive-base-inline",
                                     "demand-driven-affine-replay",
                                     "loop-guard-clamp",
                                     "fixed-point-loop-collapse", "const-prop",
                                     "cf-simplify", "dce", "loop-canon",
                                     "affine-aggregate-propagation",
                                     "vectorize-stencil"});

    // Hoist invariants before any transform that duplicates loop bodies. Multiple LICM rounds
    // handle chains where one invariant local depends on another newly hoisted local.
    schedule.insert(schedule.end(), {"pure-call-licm", "pure-call-licm", "licm-lite",
                                     "licm-lite", "licm-lite", "const-prop", "const-fold",
                                     "algebraic-simplify", "cf-simplify", "dce",
                                     "integer-range-prop",
                                     "inline-modular-multiply-fastpath",
                                     "array-region-range-prop",
                                     "bounded-remainder-reduce",
                                     "loop-canon",
                                     "lexicographic-wavefront",
                                     "lexicographic-sweep-forward",
                                     "affine-array-contraction",
                                     "lexicographic-wavefront"});

    schedule.insert(schedule.end(), {"static-table-init", "integer-range-prop",
                                     "arithmetic-recurrence-collapse", "loop-unroll", "const-prop",
                                     "const-fold", "algebraic-simplify",
                                     "cf-simplify", "dce",
                                     "loop-canon", "triangular-frontier",
                                     "interval-dp-wavefront",
                                     "row-update-interchange",
                                     "axis-swapped-shadow",
                                     "memory-cell-promote",
                                     "loop-invariant-cell-promote",
                                     "vector-lane-simplify", "vectorize-copy",
                                     "vectorize-fixed-update",
                                     "vectorize-muladd",
                                     "vectorize-axpy", "vectorize-dot-reduction",
                                     "vectorize-divadd", "vectorize-fill",
                                     "row-recurrence-interchange",
                                     "annihilator-recurrence-skip",
                                     "vector-noalias-propagation",
                                     "axis-swap-conditional-row",
                                     "axis-swap-conditional-dot",
                                     "symmetric-contraction", "unroll-and-jam",
                                     "ordered-recurrence-unroll",
                                     "const-fold", "algebraic-simplify",
                                     "cf-simplify", "dce", "loop-canon",
                                     "integer-range-prop",
                                     "piecewise-affine-floor-sum",
                                     "bounded-remainder-reduce",
                                     "parallel-mark",
                                     "modular-add-strength-reduce",
                                     "parallel-ordered-map",
                                     "piecewise-loop-partition",
                                     "partial-unroll",
                                     "const-fold",
                                     "algebraic-simplify", "cf-simplify", "dce",
                                     "parallel-modular-versioning",
                                     "parallel-ordered-map",
                                     "parallel-cyclic-schedule",
                                     "parallel-outline",
                                     "vectorize-pure-map-reduction",
                                     "partitioned-row-update",
                                     "persistent-parallel-fusion",
                                     "partitioned-parallel-fusion",
                                     "vectorize-affine",
                                     "parallel-reduction-unroll",
                                     "parallel-worker-unroll",
                                     "parallel-row-interchange",
                                     "partitioned-row-recurrence-block",
                                     "affine-cache-fastpath",
                                     "integer-range-prop"});
    return schedule;
}

std::unique_ptr<MirPass> makePass(const std::string& name) {
    if (name == "affine-state-cache") {
        return createAffineStateCachePass();
    }
    if (name == "affine-cache-fastpath") {
        return createAffineCacheFastpathPass();
    }
    if (name == "representative-aggregate-forwarding") {
        return createRepresentativeAggregateForwardingPass();
    }
    if (name == "affine-aggregate-propagation") {
        return createAffineAggregatePropagationPass();
    }
    if (name == "closed-container-repartition") {
        return createClosedContainerRepartitionPass();
    }
    if (name == "demand-driven-affine-replay") {
        return createDemandDrivenAffineReplayPass();
    }
    if (name == "memoize-pure-recursion") {
        return createMemoizePureRecursionPass();
    }
    if (name == "repeat-reduction") {
        return createRepeatReductionPass();
    }
    if (name == "repeat-modular-add") {
        return createRepeatModularAddPass();
    }
    if (name == "arithmetic-recurrence" ||
        name == "modular-multiply-idiom") {
        return createArithmeticRecurrencePass();
    }
    if (name == "arithmetic-recurrence-collapse") {
        return createArithmeticRecurrenceCollapsePass();
    }
    if (name == "piecewise-affine-floor-sum") {
        return createPiecewiseAffineFloorSumPass();
    }
    if (name == "nonnegative-range-prop") {
        return createNonnegativeRangePropPass();
    }
    if (name == "integer-range-prop") {
        return createIntegerRangePropPass();
    }
    if (name == "stage-recurrence-cache") {
        return createStageRecurrenceCachePass();
    }
    if (name == "partitionable-recurrence") {
        return createPartitionableRecurrencePass();
    }
    if (name == "inline-modular-multiply-fastpath") {
        return createInlineModularMultiplyFastPathPass();
    }
    if (name == "divide-conquer-modular-domain") {
        return createDivideConquerModularDomainPass();
    }
    if (name == "array-region-range-prop") {
        return createArrayRegionRangePropPass();
    }
    if (name == "bounded-remainder-reduce") {
        return createBoundedRemainderReducePass();
    }
    if (name == "recursive-modular-range") {
        return createRecursiveModularRangePass();
    }
    if (name == "bitwise-loop-idiom") {
        return createBitwiseLoopIdiomPass();
    }
    if (name == "tail-recursion") {
        return createTailRecursionPass();
    }
    if (name == "guarded-recurrence-batching") {
        return createGuardedRecurrenceBatchingPass();
    }
    if (name == "inline-tail-recursive") {
        return createInlineTailRecursivePass();
    }
    if (name == "recursive-base-inline") {
        return createRecursiveBaseInlinePass();
    }
    if (name == "pure-call-cse") {
        return createPureCallCsePass();
    }
    if (name == "nonzero-prop") {
        return createNonzeroPropPass();
    }
    if (name == "exact-divisibility") {
        return createExactDivisibilityPass();
    }
    if (name == "wrap-affine") {
        return createWrappingAffinePass();
    }
    if (name == "const-fold") {
        return createConstFoldPass();
    }
    if (name == "algebraic-simplify") {
        return createAlgebraicSimplifyPass();
    }
    if (name == "const-prop") {
        return createConstPropPass();
    }
    if (name == "cf-simplify") {
        return createCfSimplifyPass();
    }
    if (name == "dce") {
        return createDcePass();
    }
    if (name == "dead-global-store") {
        return createDeadGlobalStorePass();
    }
    if (name == "localize-entry-globals") {
        return createLocalizeEntryGlobalsPass();
    }
    if (name == "local-array-init") {
        return createLocalArrayInitPass();
    }
    if (name == "copy-store-back") {
        return createCopyStoreBackPass();
    }
    if (name == "axis-swapped-shadow") {
        return createAxisSwappedShadowPass();
    }
    if (name == "inline-simple") {
        return createInlineSimplePass();
    }
    if (name == "loop-canon") {
        return createLoopCanonPass();
    }
    if (name == "loop-guard-clamp") {
        return createLoopGuardClampPass();
    }
    if (name == "fixed-point-loop-collapse") {
        return createFixedPointLoopCollapsePass();
    }
    if (name == "loop-unroll") {
        return createLoopUnrollPass();
    }
    if (name == "static-table-init") {
        return createStaticTableInitPass();
    }
    if (name == "piecewise-loop-partition") {
        return createPiecewiseLoopPartitionPass();
    }
    if (name == "lexicographic-wavefront") {
        return createLexicographicWavefrontPass();
    }
    if (name == "lexicographic-sweep-forward") {
        return createLexicographicSweepForwardPass();
    }
    if (name == "affine-array-contraction") {
        return createAffineArrayContractionPass();
    }
    if (name == "licm-lite") {
        return createLicmLitePass();
    }
    if (name == "pure-call-licm") {
        return createPureCallLicmPass();
    }
    if (name == "memory-cell-promote") {
        return createMemoryCellPromotionPass();
    }
    if (name == "loop-invariant-cell-promote") {
        return createLoopInvariantCellPromotionPass();
    }
    if (name == "vectorize-muladd") {
        return createVectorizeMulAddPass();
    }
    if (name == "row-update-interchange") {
        return createRowUpdateInterchangePass();
    }
    if (name == "triangular-frontier") {
        return createTriangularFrontierPass();
    }
    if (name == "interval-dp-wavefront") {
        return createIntervalDpWavefrontPass();
    }
    if (name == "vectorize-fill") {
        return createVectorizeFillPass();
    }
    if (name == "vectorize-axpy") {
        return createVectorizeAxpyPass();
    }
    if (name == "vectorize-dot-reduction") {
        return createVectorizeDotReductionPass();
    }
    if (name == "vectorize-copy") {
        return createVectorizeCopyPass();
    }
    if (name == "vectorize-fixed-update") {
        return createFixedVectorUpdatePass();
    }
    if (name == "vector-lane-simplify") {
        return createVectorLaneSimplifyPass();
    }
    if (name == "vectorize-stencil") {
        return createVectorizeStencilPass();
    }
    if (name == "vectorize-affine") {
        return createVectorizeAffinePass();
    }
    if (name == "vectorize-divadd") {
        return createVectorizeDivAddPass();
    }
    if (name == "row-recurrence-interchange") {
        return createRowRecurrenceInterchangePass();
    }
    if (name == "annihilator-recurrence-skip") {
        return createAnnihilatorRecurrenceSkipPass();
    }
    if (name == "vector-noalias-propagation") {
        return createVectorNoAliasPropagationPass();
    }
    if (name == "axis-swap-conditional-dot") {
        return createAxisSwapConditionalDotPass();
    }
    if (name == "axis-swap-conditional-row") {
        return createAxisSwapConditionalRowPass();
    }
    if (name == "symmetric-contraction") {
        return createSymmetricContractionPass();
    }
    if (name == "ordered-recurrence-unroll") {
        return createOrderedRecurrenceUnrollPass();
    }
    if (name == "partial-unroll") {
        return createPartialUnrollPass();
    }
    if (name == "unroll-and-jam") {
        return createUnrollAndJamPass();
    }
    if (name == "parallel-mark") {
        return createParallelMarkPass();
    }
    if (name == "parallel-modular-versioning") {
        return createParallelModularVersioningPass();
    }
    if (name == "modular-add-strength-reduce") {
        return createModularAddStrengthReducePass();
    }
    if (name == "parallel-cyclic-schedule") {
        return createParallelCyclicSchedulePass();
    }
    if (name == "parallel-ordered-map") {
        return createParallelOrderedMapPass();
    }
    if (name == "parallel-outline") {
        return createParallelOutlinePass();
    }
    if (name == "partitioned-row-update") {
        return createPartitionedRowUpdatePass();
    }
    if (name == "persistent-parallel-fusion") {
        return createPersistentParallelFusionPass();
    }
    if (name == "partitioned-parallel-fusion") {
        return createPartitionedParallelFusionPass();
    }
    if (name == "parallel-worker-unroll") {
        return createParallelWorkerUnrollPass();
    }
    if (name == "parallel-reduction-unroll") {
        return createParallelReductionUnrollPass();
    }
    if (name == "vectorize-pure-map-reduction") {
        return createVectorizePureMapReductionPass();
    }
    if (name == "parallel-row-interchange") {
        return createParallelRowInterchangePass();
    }
    if (name == "partitioned-row-recurrence-block") {
        return createPartitionedRowRecurrenceBlockPass();
    }
    throw std::runtime_error("unknown MIR optimization pass: " + name);
}

std::set<std::string> presetPasses(int level) {
    if (level <= 0) {
        return {};
    }
    std::set<std::string> result;
    for (const std::string& pass : optimizedPassSchedule()) result.insert(pass);

    // A53 ablation keeps these experimental transforms opt-in: their code-growth or
    // synchronization costs outweigh their gains in the default workload mix.
    result.erase("parallel-worker-unroll");
    result.erase("vectorize-affine");
    result.erase("axis-swap-conditional-row");
    result.erase("triangular-frontier");
    return result;
}

}  // namespace mc::mir_detail

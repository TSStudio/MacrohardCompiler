#include "mir_range_analysis.h"
#include "mir_pass_support.h"

namespace mc::mir_detail {
namespace {

// The historical pass name is retained for command-line compatibility.  Its
// implementation now computes full signed integer intervals, path refinements,
// loop fixed points, and interprocedural parameter/return summaries.
class NonnegativeRangePropPass final : public MirPass {
public:
    std::string name() const override { return "nonnegative-range-prop"; }

    bool run(MirModule& module) override {
        return annotateMirIntegerRanges(module);
    }
};

class IntegerRangePropPass final : public MirPass {
public:
    std::string name() const override { return "integer-range-prop"; }

    bool run(MirModule& module) override {
        return annotateMirIntegerRanges(module);
    }
};

}  // namespace

MC_DEFINE_MIR_PASS_FACTORY(NonnegativeRangePropPass)
MC_DEFINE_MIR_PASS_FACTORY(IntegerRangePropPass)

}  // namespace mc::mir_detail

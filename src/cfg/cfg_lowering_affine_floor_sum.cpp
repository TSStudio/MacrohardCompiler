#include "cfg_lowering_internal.h"

#include <functional>
#include <limits>
#include <stdexcept>

namespace mc::cfg_detail {

namespace {

struct RuntimeVariable {
    int id = -1;
    std::string type;
};

struct RuntimeMap {
    CfgValue value;
    CfgValue valueStep;
    CfgValue product;
    CfgValue productStep;
    CfgValue divisor;
    CfgValue scale;
};

struct AffineSegmentDescriptor {
    std::int64_t lowerInclusive = 0;
    std::int64_t upperExclusive = 0;
    std::int64_t slope = 0;
    std::int64_t intercept = 0;
};

bool complementaryMaximum(
    const std::vector<AffineSegmentDescriptor>& segments,
    std::int64_t& complement) {
    if (segments.size() != 2) return false;
    const AffineSegmentDescriptor& descending = segments[0];
    const AffineSegmentDescriptor& ascending = segments[1];
    if (descending.lowerInclusive != 0 ||
        descending.upperExclusive != ascending.lowerInclusive ||
        ascending.upperExclusive !=
            static_cast<std::int64_t>(
                std::numeric_limits<std::int32_t>::max()) +
                1 ||
        descending.slope != -1 || ascending.slope != 1 ||
        ascending.intercept != 0 || descending.intercept < 0) {
        return false;
    }
    complement = descending.intercept;
    return descending.upperExclusive == (complement + 1) / 2;
}

}  // namespace

class AffineFloorSumLowerer {
public:
    AffineFloorSumLowerer(FunctionLowerer& lowerer, SourceLocation loc)
        : lowerer_(lowerer), loc_(loc) {}

    CfgValue runComplementaryMaximum(
        const std::vector<CfgValue>& arguments) {
        if (arguments.size() != 11) {
            throw std::runtime_error(
                "complementary affine signed-mod sum expects 11 operands");
        }
        CfgValue initialAccumulator = arguments[0];
        CfgValue begin = arguments[1];
        CfgValue end = arguments[2];
        CfgValue step = arguments[3];
        CfgValue complement = arguments[4];
        CfgValue multiply = arguments[5];
        CfgValue divisor = arguments[6];
        CfgValue scale = arguments[7];
        CfgValue innerModulus = arguments[8];
        CfgValue bias = arguments[9];
        CfgValue outerModulus = arguments[10];

        CfgValue count = divide(
            subtract(add(subtract(end, begin), step), constant(1)), step);
        CfgValue threshold = divide(add(complement, constant(1)), constant(2));
        RuntimeVariable lowerCount = variable(constant(0));
        ifThen(compare("slt", begin, threshold), [&] {
            CfgValue candidate = divide(
                subtract(add(subtract(threshold, begin), step), constant(1)),
                step);
            store(lowerCount, candidate);
            ifThen(compare("sgt", load(lowerCount), count),
                   [&] { store(lowerCount, count); });
        });

        RuntimeVariable accumulator = variable(initialAccumulator);
        ifThen(compare("ne", load(lowerCount), constant(0)), [&] {
            reduceLinearBranch(accumulator, subtract(complement, begin),
                               negate(step), load(lowerCount), multiply,
                               divisor, scale, innerModulus, bias, outerModulus,
                               false);
        });
        ifThen(compare("ne", load(lowerCount), count), [&] {
            CfgValue upperBegin =
                add(begin, multiplyValues(load(lowerCount), step));
            reduceLinearBranch(accumulator, upperBegin, step,
                               subtract(count, load(lowerCount)), multiply,
                               divisor, scale, innerModulus, bias, outerModulus,
                               true);
        });
        return truncate(load(accumulator));
    }

    CfgValue run(const std::vector<CfgValue>& arguments,
                 const std::vector<AffineSegmentDescriptor>& segments) {
        if (arguments.size() != 10 || segments.empty()) {
            throw std::runtime_error(
                "piecewise affine signed-mod sum has invalid operands");
        }
        CfgValue initialAccumulator = arguments[0];
        CfgValue begin = arguments[1];
        CfgValue end = arguments[2];
        CfgValue step = arguments[3];
        CfgValue multiply = arguments[4];
        CfgValue divisor = arguments[5];
        CfgValue scale = arguments[6];
        CfgValue innerModulus = arguments[7];
        CfgValue bias = arguments[8];
        CfgValue outerModulus = arguments[9];

        CfgValue count = divide(
            subtract(add(subtract(end, begin), step), constant(1)), step);
        RuntimeVariable accumulator = variable(initialAccumulator);
        for (const AffineSegmentDescriptor& segment : segments) {
            CfgValue first = progressionPrefixCount(
                begin, step, count, constant(segment.lowerInclusive));
            CfgValue finish = progressionPrefixCount(
                begin, step, count, constant(segment.upperExclusive));
            ifThen(compare("slt", first, finish), [&] {
                CfgValue induction =
                    add(begin, multiplyValues(first, step));
                CfgValue value =
                    add(multiplyValues(constant(segment.slope), induction),
                        constant(segment.intercept));
                CfgValue valueStep =
                    multiplyValues(constant(segment.slope), step);
                reduceLinearBranch(
                    accumulator, value, valueStep, subtract(finish, first),
                    multiply, divisor, scale, innerModulus, bias,
                    outerModulus, segment.slope >= 0);
            });
        }
        return truncate(load(accumulator));
    }

    CfgValue runAffineFloorSum(const std::vector<CfgValue>& arguments) {
        if (arguments.size() != 7) {
            throw std::runtime_error("affine floor sum expects 7 operands");
        }
        const CfgValue& initialAccumulator = arguments[0];
        const CfgValue& begin = arguments[1];
        const CfgValue& end = arguments[2];
        const CfgValue& step = arguments[3];
        const CfgValue& slope = arguments[4];
        const CfgValue& intercept = arguments[5];
        const CfgValue& divisor = arguments[6];
        CfgValue count = divide(
            subtract(add(subtract(end, begin), step), constant(1)), step);
        CfgValue numerator = add(multiplyValues(slope, begin), intercept);
        CfgValue numeratorStep = multiplyValues(slope, step);
        CfgValue sum =
            floorSumSigned(count, divisor, numeratorStep, numerator);
        return truncate(add(initialAccumulator, sum));
    }

private:
    FunctionLowerer& lowerer_;
    SourceLocation loc_;

    CfgValue constant(std::int64_t value) const {
        return {"i64", std::to_string(value)};
    }

    CfgValue binary(const std::string& opcode, CfgValue lhs,
                    CfgValue rhs) {
        CfgValue result = lowerer_.emitValue(
            "i64", opcode,
            opcode + " i64 " + lhs.name + ", " + rhs.name, loc_);
        lowerer_.lastInstruction().operands = {lhs, rhs};
        return result;
    }

    CfgValue add(CfgValue lhs, CfgValue rhs) {
        return binary("add", std::move(lhs), std::move(rhs));
    }

    CfgValue subtract(CfgValue lhs, CfgValue rhs) {
        return binary("sub", std::move(lhs), std::move(rhs));
    }

    CfgValue multiplyValues(CfgValue lhs, CfgValue rhs) {
        return binary("mul", std::move(lhs), std::move(rhs));
    }

    CfgValue divide(CfgValue lhs, CfgValue rhs) {
        return binary("sdiv", std::move(lhs), std::move(rhs));
    }

    CfgValue remainder(CfgValue lhs, CfgValue rhs) {
        return binary("srem", std::move(lhs), std::move(rhs));
    }

    CfgValue negate(CfgValue value) {
        return subtract(constant(0), std::move(value));
    }

    CfgValue compare(const std::string& predicate, CfgValue lhs,
                     CfgValue rhs) {
        CfgValue result = lowerer_.emitValue(
            "i1", "icmp",
            "icmp " + predicate + " i64 " + lhs.name + ", " + rhs.name,
            loc_);
        lowerer_.lastInstruction().operands = {lhs, rhs};
        lowerer_.lastInstruction().symbol = predicate;
        return result;
    }

    CfgValue booleanI64(CfgValue value) {
        CfgValue result = lowerer_.emitValue(
            "i64", "zext", "zext i1 " + value.name + " to i64", loc_);
        lowerer_.lastInstruction().operands = {value};
        return result;
    }

    CfgValue truncate(CfgValue value) {
        CfgValue result = lowerer_.emitValue(
            "i32", "trunc", "trunc i64 " + value.name + " to i32", loc_);
        lowerer_.lastInstruction().operands = {value};
        return result;
    }

    RuntimeVariable variable(CfgValue initial) {
        RuntimeVariable result{lowerer_.nextVariable_++, initial.type};
        lowerer_.writeVariable(result.id, *lowerer_.current_, initial);
        return result;
    }

    CfgValue load(const RuntimeVariable& variable) {
        return lowerer_.readVariable(variable.id, variable.type,
                                     *lowerer_.current_, loc_);
    }

    void store(const RuntimeVariable& variable, CfgValue value) {
        lowerer_.writeVariable(variable.id, *lowerer_.current_, std::move(value));
    }

    template <typename Body>
    void ifThen(CfgValue condition, Body body) {
        std::size_t thenBlock = lowerer_.createBlock("affine.sum.then");
        std::size_t joinBlock = lowerer_.createBlock("affine.sum.join");
        lowerer_.emitCondBranch(std::move(condition), thenBlock, joinBlock, loc_);

        lowerer_.sealBlock(thenBlock);
        lowerer_.current_ = thenBlock;
        body();
        if (lowerer_.current_) lowerer_.emitBranch(joinBlock, loc_);

        lowerer_.sealBlock(joinBlock);
        lowerer_.current_ = joinBlock;
    }

    template <typename Then, typename Else>
    void ifElse(CfgValue condition, Then thenBody, Else elseBody) {
        std::size_t thenBlock = lowerer_.createBlock("affine.sum.then");
        std::size_t elseBlock = lowerer_.createBlock("affine.sum.else");
        std::size_t joinBlock = lowerer_.createBlock("affine.sum.join");
        lowerer_.emitCondBranch(std::move(condition), thenBlock, elseBlock, loc_);

        lowerer_.sealBlock(thenBlock);
        lowerer_.current_ = thenBlock;
        thenBody();
        if (lowerer_.current_) lowerer_.emitBranch(joinBlock, loc_);

        lowerer_.sealBlock(elseBlock);
        lowerer_.current_ = elseBlock;
        elseBody();
        if (lowerer_.current_) lowerer_.emitBranch(joinBlock, loc_);

        lowerer_.sealBlock(joinBlock);
        lowerer_.current_ = joinBlock;
    }

    template <typename Condition, typename Body>
    void whileLoop(Condition condition, Body body) {
        std::size_t header = lowerer_.createBlock("affine.sum.cond");
        std::size_t loopBody = lowerer_.createBlock("affine.sum.body");
        std::size_t exit = lowerer_.createBlock("affine.sum.end");
        lowerer_.emitBranch(header, loc_);

        lowerer_.current_ = header;
        lowerer_.emitCondBranch(condition(), loopBody, exit, loc_);

        lowerer_.sealBlock(loopBody);
        lowerer_.current_ = loopBody;
        body();
        if (lowerer_.current_) lowerer_.emitBranch(header, loc_);

        lowerer_.sealBlock(header);
        lowerer_.sealBlock(exit);
        lowerer_.current_ = exit;
    }

    CfgValue floorDivide(CfgValue value, CfgValue divisor) {
        CfgValue quotient = divide(value, divisor);
        CfgValue residual = remainder(value, divisor);
        return subtract(quotient,
                        booleanI64(compare("slt", residual, constant(0))));
    }

    CfgValue progressionPrefixCount(CfgValue begin, CfgValue step,
                                    CfgValue count, CfgValue boundary) {
        RuntimeVariable prefix = variable(constant(0));
        ifThen(compare("slt", begin, boundary), [&] {
            CfgValue candidate = divide(
                subtract(add(subtract(boundary, begin), step), constant(1)),
                step);
            store(prefix, candidate);
            ifThen(compare("sgt", load(prefix), count),
                   [&] { store(prefix, count); });
        });
        return load(prefix);
    }

    CfgValue floorSumUnsigned(CfgValue count, CfgValue modulus,
                              CfgValue slope, CfgValue intercept) {
        RuntimeVariable n = variable(count);
        RuntimeVariable m = variable(modulus);
        RuntimeVariable a = variable(slope);
        RuntimeVariable b = variable(intercept);
        RuntimeVariable answer = variable(constant(0));
        RuntimeVariable active = variable(constant(1));
        whileLoop([&] { return compare("ne", load(active), constant(0)); }, [&] {
      ifThen(compare("sge", load(a), load(m)), [&] {
        CfgValue triangular = divide(
            multiplyValues(subtract(load(n), constant(1)), load(n)),
            constant(2));
        store(answer,
              add(load(answer),
                  multiplyValues(triangular, divide(load(a), load(m)))));
        store(a, remainder(load(a), load(m)));
      });
      ifThen(compare("sge", load(b), load(m)), [&] {
        store(answer,
              add(load(answer),
                  multiplyValues(load(n), divide(load(b), load(m)))));
        store(b, remainder(load(b), load(m)));
      });
      CfgValue maximum =
          add(multiplyValues(load(a), load(n)), load(b));
      ifElse(compare("slt", maximum, load(m)),
             [&] { store(active, constant(0)); },
             [&] {
               CfgValue oldModulus = load(m);
               store(n, divide(maximum, oldModulus));
               store(b, remainder(maximum, oldModulus));
               store(m, load(a));
               store(a, oldModulus);
             }); });
        return load(answer);
    }

    CfgValue floorSumSigned(CfgValue count, CfgValue modulus, CfgValue slope,
                            CfgValue intercept) {
        CfgValue slopeQuotient = floorDivide(slope, modulus);
        CfgValue interceptQuotient = floorDivide(intercept, modulus);
        CfgValue normalizedSlope =
            subtract(slope, multiplyValues(slopeQuotient, modulus));
        CfgValue normalizedIntercept =
            subtract(intercept, multiplyValues(interceptQuotient, modulus));
        CfgValue triangular = divide(
            multiplyValues(count, subtract(count, constant(1))), constant(2));
        return add(
            add(multiplyValues(slopeQuotient, triangular),
                multiplyValues(interceptQuotient, count)),
            floorSumUnsigned(count, modulus, normalizedSlope,
                             normalizedIntercept));
    }

    CfgValue mappedRaw(const RuntimeMap& map, CfgValue index) {
        CfgValue product =
            add(map.product, multiplyValues(map.productStep, index));
        CfgValue adjustment = multiplyValues(
            booleanI64(compare("slt", product, constant(0))),
            subtract(map.divisor, constant(1)));
        CfgValue quotient =
            floorDivide(add(product, adjustment), map.divisor);
        return add(add(map.value, multiplyValues(map.valueStep, index)),
                   multiplyValues(map.scale, quotient));
    }

    CfgValue firstOutsideBucket(const RuntimeMap& map, CfgValue count,
                                CfgValue bucket, CfgValue bucketWidth,
                                bool increasing) {
        RuntimeVariable low = variable(constant(1));
        RuntimeVariable high = variable(count);
        whileLoop([&] { return compare("slt", load(low), load(high)); }, [&] {
      CfgValue middle = add(
          load(low),
          divide(subtract(load(high), load(low)), constant(2)));
      CfgValue value = mappedRaw(map, middle);
      CfgValue boundary = increasing
                              ? multiplyValues(add(bucket, constant(1)),
                                               bucketWidth)
                              : multiplyValues(bucket, bucketWidth);
      CfgValue outside = compare(increasing ? "sge" : "slt", value,
                                 boundary);
      ifElse(outside, [&] { store(high, middle); },
             [&] { store(low, add(middle, constant(1))); }); });
        return load(low);
    }

    CfgValue firstQuotientChange(const RuntimeMap& map, CfgValue mappedOffset,
                                 CfgValue count, CfgValue modulus,
                                 CfgValue quotient, bool increasing) {
        RuntimeVariable low = variable(constant(1));
        RuntimeVariable high = variable(count);
        whileLoop([&] { return compare("slt", load(low), load(high)); }, [&] {
      CfgValue middle = add(
          load(low),
          divide(subtract(load(high), load(low)), constant(2)));
      CfgValue current = divide(subtract(mappedRaw(map, middle), mappedOffset),
                                modulus);
      CfgValue changed =
          compare(increasing ? "sgt" : "slt", current, quotient);
      ifElse(changed, [&] { store(high, middle); },
             [&] { store(low, add(middle, constant(1))); }); });
        return load(low);
    }

    CfgValue firstContributionSignChange(
        const RuntimeMap& map, CfgValue mappedOffset, CfgValue count,
        CfgValue modulus, CfgValue quotient, CfgValue bias, bool increasing) {
        RuntimeVariable low = variable(constant(1));
        RuntimeVariable high = variable(count);
        whileLoop([&] { return compare("slt", load(low), load(high)); }, [&] {
      CfgValue middle = add(
          load(low),
          divide(subtract(load(high), load(low)), constant(2)));
      CfgValue value = subtract(mappedRaw(map, middle), mappedOffset);
      CfgValue contribution =
          add(subtract(value, multiplyValues(quotient, modulus)), bias);
      CfgValue changed = compare(increasing ? "sge" : "sle", contribution,
                                 constant(0));
      ifElse(changed, [&] { store(high, middle); },
             [&] { store(low, add(middle, constant(1))); }); });
        return load(low);
    }

    CfgValue mappedSum(const RuntimeMap& map, CfgValue count,
                       CfgValue mappedOffset) {
        CfgValue adjustment = multiplyValues(
            booleanI64(compare("slt", map.product, constant(0))),
            subtract(map.divisor, constant(1)));
        CfgValue quotientSum = floorSumSigned(
            count, map.divisor, map.productStep, add(map.product, adjustment));
        CfgValue triangular = divide(
            multiplyValues(count, subtract(count, constant(1))), constant(2));
        CfgValue valueSum =
            add(multiplyValues(count, map.value),
                multiplyValues(map.valueStep, triangular));
        return subtract(add(valueSum, multiplyValues(map.scale, quotientSum)),
                        multiplyValues(mappedOffset, count));
    }

    void applySameSignRun(RuntimeVariable accumulator, const RuntimeMap& map,
                          CfgValue mappedOffset, CfgValue count,
                          CfgValue innerModulus, CfgValue quotient,
                          CfgValue bias, CfgValue outerModulus) {
        CfgValue sum = add(
            subtract(mappedSum(map, count, mappedOffset),
                     multiplyValues(multiplyValues(quotient, innerModulus), count)),
            multiplyValues(bias, count));
        store(accumulator,
              remainder(add(load(accumulator), sum), outerModulus));
    }

    RuntimeMap suffixMap(const RuntimeMap& map, CfgValue cursor) {
        return {add(map.value, multiplyValues(map.valueStep, cursor)),
                map.valueStep,
                add(map.product, multiplyValues(map.productStep, cursor)),
                map.productStep,
                map.divisor,
                map.scale};
    }

    void reduceMappedBucket(RuntimeVariable accumulator, const RuntimeMap& map,
                            CfgValue count, CfgValue mappedOffset,
                            CfgValue innerModulus, CfgValue bias,
                            CfgValue outerModulus, bool increasing) {
        RuntimeVariable cursor = variable(constant(0));
        whileLoop([&] { return compare("slt", load(cursor), count); }, [&] {
      RuntimeMap suffix = suffixMap(map, load(cursor));
      CfgValue remaining = subtract(count, load(cursor));
      CfgValue first = subtract(mappedRaw(suffix, constant(0)), mappedOffset);
      CfgValue quotient = divide(first, innerModulus);
      RuntimeVariable length = variable(remaining);
      CfgValue last = subtract(
          mappedRaw(suffix, subtract(remaining, constant(1))), mappedOffset);
      ifThen(compare("ne", divide(last, innerModulus), quotient), [&] {
        store(length,
              firstQuotientChange(suffix, mappedOffset, remaining,
                                  innerModulus, quotient, increasing));
      });

      CfgValue firstContribution =
          add(subtract(first, multiplyValues(quotient, innerModulus)), bias);
      CfgValue lastContribution = add(
          subtract(subtract(mappedRaw(suffix, subtract(load(length), constant(1))),
                            mappedOffset),
                   multiplyValues(quotient, innerModulus)),
          bias);
      RuntimeVariable firstLength = variable(load(length));
      CfgValue crossing =
          increasing
              ? booleanAnd(compare("slt", firstContribution, constant(0)),
                           compare("sge", lastContribution, constant(0)))
              : booleanAnd(compare("sgt", firstContribution, constant(0)),
                           compare("sle", lastContribution, constant(0)));
      ifThen(crossing, [&] {
        store(firstLength, firstContributionSignChange(
                               suffix, mappedOffset, load(length),
                               innerModulus, quotient, bias, increasing));
      });
      applySameSignRun(accumulator, suffix, mappedOffset, load(firstLength),
                       innerModulus, quotient, bias, outerModulus);
      ifThen(compare("slt", load(firstLength), load(length)), [&] {
        RuntimeMap second = suffixMap(suffix, load(firstLength));
        applySameSignRun(accumulator, second, mappedOffset,
                         subtract(load(length), load(firstLength)),
                         innerModulus, quotient, bias, outerModulus);
      });
      store(cursor, add(load(cursor), load(length))); });
    }

    CfgValue booleanAnd(CfgValue lhs, CfgValue rhs) {
        CfgValue result = lowerer_.emitValue(
            "i1", "and", "and i1 " + lhs.name + ", " + rhs.name, loc_);
        lowerer_.lastInstruction().operands = {lhs, rhs};
        return result;
    }

    void reduceProductBucket(RuntimeVariable accumulator, const RuntimeMap& map,
                             CfgValue count, CfgValue innerModulus,
                             CfgValue bias, CfgValue outerModulus,
                             bool increasing) {
        const CfgValue half = constant(2147483648LL);
        const CfgValue width = constant(4294967296LL);
        RuntimeVariable cursor = variable(constant(0));
        whileLoop([&] { return compare("slt", load(cursor), count); }, [&] {
      RuntimeMap suffix = suffixMap(map, load(cursor));
      CfgValue remaining = subtract(count, load(cursor));
      CfgValue raw = mappedRaw(suffix, constant(0));
      CfgValue bucket = floorDivide(raw, half);
      RuntimeVariable length = variable(remaining);
      CfgValue lastBucket = floorDivide(
          mappedRaw(suffix, subtract(remaining, constant(1))), half);
      ifThen(compare("ne", lastBucket, bucket), [&] {
        store(length, firstOutsideBucket(suffix, remaining, bucket, half,
                                         increasing));
      });
      CfgValue offset = multiplyValues(
          floorDivide(add(bucket, constant(1)), constant(2)), width);
      reduceMappedBucket(accumulator, suffix, load(length), offset,
                         innerModulus, bias, outerModulus, increasing);
      store(cursor, add(load(cursor), load(length))); });
    }

    void reduceLinearBranch(RuntimeVariable accumulator, CfgValue value,
                            CfgValue valueStep, CfgValue count,
                            CfgValue multiply, CfgValue divisor, CfgValue scale,
                            CfgValue innerModulus, CfgValue bias,
                            CfgValue outerModulus, bool increasing) {
        const CfgValue half = constant(2147483648LL);
        const CfgValue width = constant(4294967296LL);
        CfgValue product = multiplyValues(multiply, value);
        CfgValue productStep = multiplyValues(multiply, valueStep);
        RuntimeVariable cursor = variable(constant(0));
        whileLoop([&] { return compare("slt", load(cursor), count); }, [&] {
      CfgValue current =
          add(product, multiplyValues(productStep, load(cursor)));
      CfgValue bucket = floorDivide(current, half);
      RuntimeVariable length = variable(subtract(count, load(cursor)));
      ifThen(compare("sgt", productStep, constant(0)), [&] {
        CfgValue boundary = multiplyValues(add(bucket, constant(1)), half);
        CfgValue available = divide(
            subtract(add(subtract(boundary, current), productStep),
                     constant(1)),
            productStep);
        ifThen(compare("slt", available, load(length)),
               [&] { store(length, available); });
      });
      ifThen(compare("slt", productStep, constant(0)), [&] {
        CfgValue boundary = multiplyValues(bucket, half);
        CfgValue available = add(
            divide(subtract(current, boundary), negate(productStep)),
            constant(1));
        ifThen(compare("slt", available, load(length)),
               [&] { store(length, available); });
      });
      CfgValue offset = multiplyValues(
          floorDivide(add(bucket, constant(1)), constant(2)), width);
      RuntimeMap map{add(value, multiplyValues(valueStep, load(cursor))),
                     valueStep,
                     subtract(current, offset),
                     productStep,
                     divisor,
                     scale};
      reduceProductBucket(accumulator, map, load(length), innerModulus, bias,
                          outerModulus, increasing);
      store(cursor, add(load(cursor), load(length))); });
    }
};

CfgValue FunctionLowerer::lowerPiecewiseAffineSignedModSum(
    const MirExpr& expr) {
    if (expr.operands.size() < 14 ||
        (expr.operands.size() - 10) % 4 != 0) {
        throw std::runtime_error(
            "piecewise affine signed-mod sum has malformed segment encoding");
    }
    const std::size_t segmentCount = (expr.operands.size() - 10) / 4;
    std::vector<AffineSegmentDescriptor> segments;
    segments.reserve(segmentCount);
    for (std::size_t index = 0; index < segmentCount; ++index) {
        const std::size_t base = 4 + index * 4;
        for (std::size_t field = 0; field < 4; ++field) {
            if (expr.operands[base + field]->kind != MirExprKind::Const) {
                throw std::runtime_error(
                    "piecewise affine segment descriptor must be constant");
            }
        }
        segments.push_back(
            {std::stoll(expr.operands[base]->value),
             std::stoll(expr.operands[base + 1]->value),
             std::stoll(expr.operands[base + 2]->value),
             std::stoll(expr.operands[base + 3]->value)});
    }

    std::vector<CfgValue> arguments;
    arguments.reserve(10);
    for (std::size_t index = 0; index < 4; ++index) {
        const MirExprPtr& operand = expr.operands[index];
        arguments.push_back(castTo(lowerExpr(*operand), "i64", operand->loc));
    }
    const std::size_t tail = 4 + segmentCount * 4;
    for (std::size_t index = tail; index < expr.operands.size(); ++index) {
        const MirExprPtr& operand = expr.operands[index];
        arguments.push_back(castTo(lowerExpr(*operand), "i64", operand->loc));
    }
    AffineFloorSumLowerer lowerer(*this, expr.loc);
    std::int64_t complement = 0;
    if (complementaryMaximum(segments, complement)) {
        std::vector<CfgValue> specialized;
        specialized.reserve(11);
        specialized.insert(specialized.end(), arguments.begin(),
                           arguments.begin() + 4);
        specialized.push_back({"i64", std::to_string(complement)});
        specialized.insert(specialized.end(), arguments.begin() + 4,
                           arguments.end());
        return lowerer.runComplementaryMaximum(specialized);
    }
    return lowerer.run(arguments, segments);
}

CfgValue FunctionLowerer::lowerAffineFloorSum(const MirExpr& expr) {
    if (expr.operands.size() != 7) {
        throw std::runtime_error("affine floor sum has malformed operands");
    }
    std::vector<CfgValue> arguments;
    arguments.reserve(expr.operands.size());
    for (const MirExprPtr& operand : expr.operands) {
        arguments.push_back(castTo(lowerExpr(*operand), "i64", operand->loc));
    }
    return AffineFloorSumLowerer(*this, expr.loc).runAffineFloorSum(arguments);
}

}  // namespace mc::cfg_detail

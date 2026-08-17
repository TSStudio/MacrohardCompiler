#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cfg_optimizations.h"
#include "cfg_lowering_utils.h"

namespace mc::cfg_opt_detail {

using Dominators = std::vector<std::vector<std::uint64_t>>;

bool isNamedValue(const CfgValue& value);
bool isConstant(const CfgValue& value);
std::int64_t intConstant(const CfgValue& value);
CfgValue intValue(const std::string& type, std::int64_t value);
double floatConstant(const CfgValue& value);
CfgValue floatValue(const std::string& type, double value);
bool constantTruth(const CfgValue& value);
std::int64_t signed64Bits(std::uint64_t bits);
bool isPure(const CfgInstruction& instruction);
bool isHoistable(const CfgInstruction& instruction);
bool instructionClobbersMemory(const CfgInstruction& instruction);
std::int64_t cfgTypeSize(const Type& type);
CfgValue resolveValue(
    CfgValue value,
    const std::unordered_map<std::string, CfgValue>& replacements);
void rewriteFunction(
    CfgFunction& function,
    const std::unordered_map<std::string, CfgValue>& replacements);

bool eliminateTrivialPhis(CfgFunction& function);
bool rebuildEdges(CfgFunction& function);
bool runSccp(CfgFunction& function);
bool runRangePropagation(CfgFunction& function);
bool runAlgebraicSimplify(CfgFunction& function);
bool runStrengthReduction(CfgFunction& function);
bool runShiftAddRecurrenceFusion(CfgFunction& function);
bool runRemainderTestSimplify(CfgFunction& function);
std::string expressionKey(const CfgInstruction& instruction);
bool runLocalCse(CfgFunction& function);
bool sameValue(const CfgValue& lhs, const CfgValue& rhs);
bool runLocalMemoryForwarding(CfgFunction& function);
bool runSinglePredecessorCse(CfgFunction& function);
bool runSmallDiamondIfConversion(CfgFunction& function);
void countValue(const CfgValue& value,
                std::unordered_map<std::string, std::size_t>& uses);
bool runDce(CfgFunction& function);

Dominators computeDominators(const CfgFunction& function);
bool dominates(const Dominators& dom, std::size_t dominator,
               std::size_t block);
std::vector<std::size_t> computeImmediateDominators(
    const CfgFunction& function, const Dominators& dominators);
std::vector<std::vector<std::size_t>> dominatorTree(
    const CfgFunction& function, const std::vector<std::size_t>& idom);
std::vector<std::unordered_set<std::size_t>> dominanceFrontiers(
    const CfgFunction& function, const std::vector<std::size_t>& idom);
std::string freshValueName(const CfgFunction& function,
                           const std::string& prefix);
std::int32_t wrappingProduct(std::int64_t lhs, std::int64_t rhs);

bool runGlobalScalarLocalization(CfgModule& module);
bool propagateConstantScalarGlobals(CfgModule& module);
bool analyzeLoopsAndLicm(CfgFunction& function);
bool runInductionStrengthReduction(CfgFunction& function);
bool runPointerInductionStrengthReduction(
    CfgFunction& function,
    const std::unordered_set<std::string>& constantGlobals);
bool runHotLeafInlining(CfgModule& module);
bool runHotConstantArgumentInlining(CfgModule& module);
void runEarlyScalarCleanup(CfgFunction& function);

}  // namespace mc::cfg_opt_detail

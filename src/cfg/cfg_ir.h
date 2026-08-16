#pragma once

#include <iosfwd>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ir.h"
#include "source.h"

namespace mc {

struct CfgValue {
    std::string type;
    std::string name;

    bool valid() const { return !type.empty() && !name.empty(); }
};

enum class CfgVectorExprOpcode {
    Constant,
    Induction,
    Invariant,
    Negate,
    Add,
    Subtract,
    Multiply,
    SignedDivideConstant,
    SignedRemainderConstant,
    BitAnd,
    BitOr,
    BitXor,
    ShiftLeftConstant,
    ShiftRightConstant,
    SignedMinimum,
    SignedMaximum,
};

struct CfgVectorExprNode {
    CfgVectorExprOpcode opcode = CfgVectorExprOpcode::Constant;
    int lhs = -1;
    int rhs = -1;
    int operandIndex = -1;
    std::int64_t immediate = 0;
};

struct CfgInstruction {
    SourceLocation loc;
    std::string result;
    std::string opcode;
    std::string llvmText;
    CfgValue resultValue;
    std::vector<CfgValue> operands;
    Type objectType;
    std::string symbol;
    std::int64_t immediate = 0;
    bool flag = false;
    bool pureCall = false;
    bool instrumentationBarrier = false;
    std::vector<CfgVectorExprNode> vectorExpression;
};

struct CfgPhiIncoming {
    CfgValue value;
    std::size_t predecessor = 0;
};

struct CfgPhi {
    SourceLocation loc;
    CfgValue result;
    std::vector<CfgPhiIncoming> incoming;
};

enum class CfgTerminatorKind {
    None,
    Branch,
    CondBranch,
    Return,
    Unreachable,
};

struct CfgTerminator {
    CfgTerminatorKind kind = CfgTerminatorKind::None;
    SourceLocation loc;
    CfgValue condition;
    CfgValue returnValue;
    std::size_t target = 0;
    std::size_t trueTarget = 0;
    std::size_t falseTarget = 0;
};

struct CfgBlock {
    std::size_t id = 0;
    std::string name;
    bool sealed = false;
    std::vector<std::size_t> predecessors;
    std::vector<std::size_t> successors;
    std::vector<CfgPhi> phis;
    std::vector<CfgInstruction> instructions;
    CfgTerminator terminator;
};

struct CfgParameter {
    std::string sourceName;
    CfgValue value;
};

struct CfgLoopInfo {
    std::size_t header = 0;
    std::size_t latch = 0;
    std::size_t preheader = 0;
    bool hasPreheader = false;
    std::vector<std::size_t> blocks;
    std::vector<std::size_t> exits;
    std::string inductionValue;
    CfgValue initialValue;
    std::int64_t step = 0;
    std::vector<std::string> derivedInductions;
};

struct CfgFunction {
    SourceLocation loc;
    std::string name;
    std::string returnType;
    std::vector<CfgParameter> params;
    std::vector<CfgInstruction> entryPrologue;
    std::vector<std::unique_ptr<CfgBlock>> blocks;
    std::vector<CfgLoopInfo> loops;
};

struct CfgGlobal {
    std::string name;
    Type type;
    bool isConst = false;
    std::size_t elementCount = 0;
    bool zeroInitialized = false;
    std::vector<std::uint32_t> initializer;
};

struct CfgString {
    std::string name;
    std::string bytes;
};

struct CfgParallelRegion {
    std::string name;
    std::string worker;
    std::vector<std::string> captureTypes;
    std::string reductionOp;
    std::int64_t reductionModulus = 0;
    std::int64_t minTrip = 1;
    int strideCapture = -1;
    int cyclicStrideCapture = -1;
    int threadCount = 4;
    bool persistent = false;
};

struct CfgModule {
    std::string sourcePath;
    std::vector<CfgGlobal> globals;
    std::vector<CfgString> strings;
    std::vector<std::string> globalDefinitions;
    std::vector<std::string> declarations;
    std::vector<std::string> stringDefinitions;
    std::vector<CfgParallelRegion> parallelRegions;
    std::vector<CfgFunction> functions;
};

CfgModule lowerStructuredMirToCfg(const MirModule& module);
void verifyCfg(const CfgModule& module);
void writeCfgXml(std::ostream& out, const CfgModule& module);
void writeLlvmIr(std::ostream& out, const CfgModule& module);
std::string formatCfgInstruction(const CfgInstruction& instruction);

}  // namespace mc

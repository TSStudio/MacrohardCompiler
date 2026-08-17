#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "cfg_ir.h"
#include "finals_vector_syntax.h"

namespace mc::cfg_detail {

struct Signature {
    Type returnType;
    std::vector<Type> params;
    bool variadic = false;
    bool builtin = false;
    bool instrumentationBarrier = false;
};

enum class BindingStorage {
    ScalarSsa,
    ScalarMemory,
    ArrayMemory,
};

struct Binding {
    std::string sourceName;
    Type type;
    BindingStorage storage = BindingStorage::ScalarSsa;
    int variable = -1;
    CfgValue pointer;
    bool parameterArray = false;
};

struct ConstAtom {
    ScalarKind scalar = ScalarKind::Invalid;
    std::int64_t integer = 0;
    double floating = 0.0;
    bool known = false;
};

struct GlobalData {
    Type type;
    std::vector<ConstAtom> values;
    bool isConst = false;
};

std::vector<const MirExpr*> initializerSlots(const MirDecl& decl);

class ModuleLowerer;
class AffineFloorSumLowerer;

class FunctionLowerer {
public:
    FunctionLowerer(ModuleLowerer& owner, const MirFunction& mir,
                    const std::unordered_map<std::string, Binding>& globals,
                    const std::unordered_map<std::string, Signature>& signatures);

    CfgFunction run();

private:
    friend class AffineFloorSumLowerer;
    struct LoopTargets {
        std::size_t breakTarget = 0;
        std::size_t continueTarget = 0;
    };

    struct AddressResult {
        CfgValue pointer;
        Type pointeeType;
        bool bareParameterArray = false;
    };

    ModuleLowerer& owner_;
    const MirFunction& mir_;
    const std::unordered_map<std::string, Binding>& globals_;
    const std::unordered_map<std::string, Signature>& signatures_;
    CfgFunction function_;
    std::optional<std::size_t> current_;
    std::vector<std::unordered_map<std::string, Binding>> scopes_;
    std::vector<LoopTargets> loops_;
    std::unordered_map<int, std::unordered_map<std::size_t, CfgValue>> definitions_;
    std::vector<std::unordered_map<int, std::size_t>> incompletePhis_;
    int nextVariable_ = 0;
    std::size_t nextValue_ = 0;
    std::size_t nextBlock_ = 0;

    CfgBlock& block(std::size_t id) { return *function_.blocks.at(id); }
    const CfgBlock& block(std::size_t id) const { return *function_.blocks.at(id); }
    CfgBlock& currentBlock();
    std::size_t createBlock(const std::string& hint);
    std::string freshValue();
    CfgValue emitValue(const std::string& type, const std::string& opcode,
                       const std::string& rhs, SourceLocation loc);
    void emitVoid(const std::string& opcode, const std::string& text, SourceLocation loc);
    CfgInstruction& lastInstruction() { return currentBlock().instructions.back(); }
    void addEdge(std::size_t from, std::size_t to);
    void emitBranch(std::size_t target, SourceLocation loc);
    void emitCondBranch(CfgValue condition, std::size_t trueTarget,
                        std::size_t falseTarget, SourceLocation loc);
    void emitReturn(CfgValue value, SourceLocation loc);

    void sealBlock(std::size_t id);
    CfgValue addPhi(std::size_t blockId, int variable, const std::string& type,
                    SourceLocation loc, bool incomplete);
    CfgValue readVariable(int variable, const std::string& type, std::size_t blockId,
                          SourceLocation loc);
    void writeVariable(int variable, std::size_t blockId, CfgValue value);

    void pushScope();
    void popScope();
    const Binding* lookup(const std::string& name) const;
    void bind(Binding binding);

    CfgValue lowerExpr(const MirExpr& expr);
    CfgValue lowerPiecewiseAffineSignedModSum(const MirExpr& expr);
    CfgValue lowerAffineFloorSum(const MirExpr& expr);
    bool isSpeculatableIntegerExpr(const MirExpr& expr) const;
    CfgValue lowerBinary(const MirExpr& expr, CfgValue lhs);
    CfgValue lowerIntegerVectorDivision(const MirExpr& expr, CfgValue lhs);
    CfgValue lowerLogical(const MirExpr& expr, CfgValue lhs);
    CfgValue lowerCall(const MirExpr& expr);
    AddressResult lowerAddress(const MirAddress& address);
    CfgValue decayAddress(const MirExpr& expr, AddressResult address);
#if MC_FINAL_VEC_DYNAMIC_LANE
    CfgValue lowerDynamicVectorExtract(const MirExpr& expr);
    CfgValue lowerDynamicVectorInsert(const MirExpr& expr);
    CfgValue createVectorLaneScratch(const Type& vectorType, SourceLocation loc);
    CfgValue dynamicVectorLanePointer(CfgValue scratch, CfgValue index,
                                      const Type& elementType, SourceLocation loc);
#endif
    CfgValue castTo(CfgValue value, const std::string& target, SourceLocation loc);
    CfgValue toBoolean(CfgValue value, SourceLocation loc);
    CfgValue booleanAsInt(CfgValue value, SourceLocation loc);
    CfgValue zeroValue(const Type& type) const;

    void lowerStmt(const MirStmt& stmt);
    void lowerBlock(const MirStmt& stmt);
    void lowerLocal(const MirDecl& decl);
    void lowerIf(const MirStmt& stmt);
    void lowerWhile(const MirStmt& stmt);
    void lowerVectorMulAdd(const MirStmt& stmt);
    void lowerVectorFill(const MirStmt& stmt);
    void lowerVectorAxpy(const MirStmt& stmt);
    void lowerVectorDivAdd(const MirStmt& stmt);
    void lowerParallelFor(const MirStmt& stmt);
    void initializeArray(const Binding& binding, const MirDecl& decl);
    CfgValue elementPointer(const Binding& binding, const std::vector<CfgValue>& indices,
                            SourceLocation loc);
};

class ModuleLowerer {
public:
    explicit ModuleLowerer(const MirModule& mir) : mir_(mir) {}

    CfgModule run();
    CfgValue internString(const std::string& literal);
    void requireMemset() { usesMemset_ = true; }
    void registerParallelRegion(CfgParallelRegion region);

private:
    const MirModule& mir_;
    CfgModule result_;
    std::unordered_map<std::string, Signature> signatures_;
    std::unordered_map<std::string, Binding> globalBindings_;
    std::unordered_map<std::string, GlobalData> globalData_;
    std::size_t nextString_ = 0;
    bool usesMemset_ = false;

    void collectSignatures();
    void lowerGlobals();
    void lowerDeclarations();
};

}  // namespace mc::cfg_detail

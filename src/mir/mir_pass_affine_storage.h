#pragma once

#include "mir_pass_support.h"

namespace mc::mir_detail::affine_storage {

struct LoopAxis {
    MirStmt* loop = nullptr;
    MirStmt* latch = nullptr;
    std::string induction;
    const MirExpr* upper = nullptr;
    std::int64_t lower = 0;
};

struct LoopNest {
    std::vector<LoopAxis> axes;
};

struct ContractionProof {
    MirFunction* function = nullptr;
    MirStmt* fill = nullptr;
    MirStmt* fillStore = nullptr;
    MirStmt* update = nullptr;
    MirStmt* updateStore = nullptr;
    LoopNest fillNest;
    LoopNest updateNest;
    MirExprPtr initialValue;
    std::string object;
    Type objectType;
    std::size_t fillIndex = 0;
    std::size_t updateIndex = 0;
    std::size_t ringPlanes = 0;
};

struct SliceDemand {
    MirExpr* addressExpr = nullptr;
    std::vector<MirExprPtr> prefix;
    std::string snapshot;
};

MirStmtPtr makeBlock(SourceLocation loc);
MirExprPtr makeSelect(SourceLocation loc, MirExprPtr condition,
                      MirExprPtr whenTrue, MirExprPtr whenFalse);
MirExprPtr makeArrayLoad(SourceLocation loc, const std::string& name,
                         std::vector<MirExprPtr> indices);
MirStmtPtr makeArrayStore(SourceLocation loc, const std::string& name,
                          std::vector<MirExprPtr> indices, MirExprPtr value);
bool proveConstantFill(
    MirStmt& statement, ContractionProof& proof,
    const std::unordered_map<std::string, bool>& pureFunctions);
bool proveUpdate(MirStmt& statement, ContractionProof& proof);
bool containsObjectStmt(const MirStmt& statement, const std::string& object);
bool collectDemands(const MirModule& module, ContractionProof& proof,
                    std::vector<SliceDemand>& demands);

}  // namespace mc::mir_detail::affine_storage

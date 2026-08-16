#pragma once

#include "mir_pass_support.h"

namespace mc::mir_detail {

struct AffineCopyTransferProof {
    const MirFunction* function = nullptr;
    std::size_t arrayParameter = 0;
    std::vector<std::size_t> scalarParameters;
    std::vector<MirStmtPtr> scalarPrologue;
    std::string outerInduction;
    std::string innerInduction;
    MirExprPtr outerExtent;
    MirExprPtr innerExtent;
    MirExprPtr activeCondition;
    MirExprPtr sourceIndex;
};

struct PointwiseInitializerProof {
    std::size_t statementIndex = 0;
    std::string induction;
    MirExprPtr upper;
    MirExprPtr value;
};

struct SparseArrayDemandProof {
    MirFunction* caller = nullptr;
    std::string array;
    PointwiseInitializerProof initializer;
    AffineCopyTransferProof transfer;
    std::size_t callStatementIndex = 0;
    std::string callInduction;
    MirExprPtr callUpper;
    std::vector<MirExprPtr> callOperands;
    std::size_t consumerStatementIndex = 0;
    std::string consumerInduction;
    MirExprPtr consumerUpper;
    MirExprPtr demandIndex;
};

bool proveAffineCopyTransfer(const MirFunction& function,
                             AffineCopyTransferProof& proof);
bool findSparseArrayDemandProof(MirModule& module,
                                const AffineCopyTransferProof& transfer,
                                SparseArrayDemandProof& proof,
                                const std::unordered_map<std::string, bool>&
                                    pureFunctions);
bool materializeSparseArrayDemand(MirModule& module,
                                  SparseArrayDemandProof proof,
                                  std::size_t sequence);

}  // namespace mc::mir_detail

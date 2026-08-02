#include "mir_pass_support.h"

#include "parallel_config.h"

namespace mc::mir_detail {
namespace {

bool metadataIs(const MirStmt& statement, const std::string& key,
                const std::string& value) {
    auto found = statement.metadata.find(key);
    return found != statement.metadata.end() && found->second == value;
}

bool canonicalForwardLoop(const MirStmt& loop, std::string& induction,
                          const MirExpr*& upper, std::int64_t& lower) {
    if (loop.kind != MirStmtKind::While || !loop.body || !loop.condition ||
        loop.condition->kind != MirExprKind::Binary ||
        loop.condition->op != "<" || loop.condition->operands.size() != 2 ||
        !metadataIs(loop, "canonical", "true") ||
        !metadataIs(loop, "step", "1")) {
        return false;
    }
    auto inductionMetadata = loop.metadata.find("induction");
    auto lowerMetadata = loop.metadata.find("lower");
    if (inductionMetadata == loop.metadata.end() ||
        lowerMetadata == loop.metadata.end()) {
        return false;
    }
    induction = inductionMetadata->second;
    if (induction.empty() ||
        !isLoadOf(loop.condition->operands[0].get(), induction) ||
        !parseExactInt(lowerMetadata->second, lower)) {
        return false;
    }
    upper = loop.condition->operands[1].get();
    return upper != nullptr;
}

void directLoops(MirStmt& statement, std::vector<MirStmt*>& loops) {
    if (statement.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement.statements) {
            if (child) directLoops(*child, loops);
        }
        return;
    }
    if (statement.kind == MirStmtKind::While) loops.push_back(&statement);
}

struct LoopNest {
    std::vector<MirStmt*> loops;
    std::vector<MirStmt*> parents;
    std::vector<std::size_t> parentIndices;
    std::vector<std::string> inductions;
    std::vector<const MirExpr*> uppers;
    std::vector<std::int64_t> lowers;
};

bool findChildLoop(MirStmt& body, MirStmt*& child, MirStmt*& parent,
                   std::size_t& parentIndex) {
    if (body.kind != MirStmtKind::Block) return false;
    child = nullptr;
    for (std::size_t index = 0; index < body.statements.size(); ++index) {
        MirStmtPtr& statement = body.statements[index];
        if (!statement) continue;
        std::vector<MirStmt*> loops;
        directLoops(*statement, loops);
        if (loops.empty()) continue;
        if (loops.size() != 1 || child) return false;
        child = loops.front();
        parent = &body;
        parentIndex = index;
    }
    return child != nullptr;
}

bool extractLoopNest(MirStmt& root, LoopNest& nest) {
    MirStmt* loop = &root;
    while (loop) {
        std::string induction;
        const MirExpr* upper = nullptr;
        std::int64_t lower = 0;
        if (!canonicalForwardLoop(*loop, induction, upper, lower)) return false;
        nest.loops.push_back(loop);
        nest.inductions.push_back(std::move(induction));
        nest.uppers.push_back(upper);
        nest.lowers.push_back(lower);

        MirStmt* child = nullptr;
        MirStmt* parent = nullptr;
        std::size_t parentIndex = 0;
        if (!findChildLoop(*loop->body, child, parent, parentIndex)) break;
        nest.parents.push_back(parent);
        nest.parentIndices.push_back(parentIndex);
        loop = child;
    }
    return !nest.loops.empty();
}

void collectStores(MirStmt& statement, std::vector<MirStmt*>& stores,
                   bool& nestedControl) {
    if (statement.kind == MirStmtKind::While ||
        statement.kind == MirStmtKind::ParallelFor ||
        statement.kind == MirStmtKind::If) {
        nestedControl = true;
        return;
    }
    if (statement.kind == MirStmtKind::Store) stores.push_back(&statement);
    if (statement.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : statement.statements) {
            if (child) collectStores(*child, stores, nestedControl);
        }
    }
}

bool currentAddress(const MirAddress& address,
                    const std::vector<std::string>& inductions) {
    if (address.indices.size() != inductions.size()) return false;
    for (std::size_t index = 0; index < inductions.size(); ++index) {
        if (!isLoadOf(address.indices[index].get(), inductions[index])) return false;
    }
    return true;
}

struct FillProof {
    std::string array;
    MirExprPtr value;
    LoopNest nest;
};

bool proveConstantFill(MirStmt& statement, FillProof& proof) {
    if (!extractLoopNest(statement, proof.nest)) return false;
    MirStmt& body = *proof.nest.loops.back()->body;
    std::vector<MirStmt*> stores;
    bool nestedControl = false;
    collectStores(body, stores, nestedControl);
    if (nestedControl) return false;

    MirStmt* fill = nullptr;
    for (MirStmt* store : stores) {
        if (!store->address || store->address->indices.empty()) continue;
        if (!currentAddress(*store->address, proof.nest.inductions) ||
            !store->expr || !isScalarConst(*store->expr)) {
            return false;
        }
        if (fill && fill->address->name != store->address->name) return false;
        if (fill && !sameVectorExpr(*fill->expr, *store->expr)) return false;
        fill = store;
    }
    if (!fill) return false;
    for (std::size_t dimension = 0; dimension < proof.nest.loops.size();
         ++dimension) {
        if (proof.nest.lowers[dimension] != 0) return false;
    }
    proof.array = fill->address->name;
    proof.value = cloneMirExpr(*fill->expr);
    return true;
}

bool updateDomainInsideFill(const FillProof& fill, const LoopNest& update) {
    if (fill.nest.loops.size() != update.loops.size()) return false;
    for (std::size_t dimension = 0; dimension < update.loops.size(); ++dimension) {
        if (update.lowers[dimension] < 0) return false;
        const MirExpr& fillUpper = *fill.nest.uppers[dimension];
        const MirExpr& updateUpper = *update.uppers[dimension];
        if (sameVectorExpr(fillUpper, updateUpper)) continue;
        if (updateUpper.kind != MirExprKind::Binary || updateUpper.op != "-" ||
            updateUpper.operands.size() != 2 ||
            !sameVectorExpr(fillUpper, *updateUpper.operands[0]) ||
            !isScalarConst(*updateUpper.operands[1]) ||
            intValue(*updateUpper.operands[1]) < 0) {
            return false;
        }
    }
    return true;
}

std::int64_t upperMargin(const MirExpr& fillUpper,
                         const MirExpr& updateUpper) {
    if (sameVectorExpr(fillUpper, updateUpper)) return 0;
    return intValue(*updateUpper.operands[1]);
}

bool affineOffsets(const MirAddress& address, const LoopNest& nest,
                   std::vector<std::int64_t>& offsets) {
    if (address.indices.size() != nest.inductions.size()) return false;
    offsets.clear();
    for (std::size_t dimension = 0; dimension < nest.inductions.size();
         ++dimension) {
        std::int64_t coefficient = 0;
        std::int64_t offset = 0;
        if (!affineInductionIndex(*address.indices[dimension],
                                  nest.inductions[dimension], coefficient,
                                  offset) ||
            coefficient != 1) {
            return false;
        }
        offsets.push_back(offset);
    }
    return true;
}

bool inFilledDomain(const FillProof& fill, const LoopNest& update,
                    const std::vector<std::int64_t>& offsets) {
    for (std::size_t dimension = 0; dimension < offsets.size(); ++dimension) {
        if (update.lowers[dimension] + offsets[dimension] < 0) return false;
        const std::int64_t margin = upperMargin(
            *fill.nest.uppers[dimension], *update.uppers[dimension]);
        if (offsets[dimension] > margin) return false;
    }
    return true;
}

int lexicographicDirection(const std::vector<std::int64_t>& offsets) {
    for (std::int64_t offset : offsets) {
        if (offset < 0) return -1;
        if (offset > 0) return 1;
    }
    return 0;
}

struct UpdateProof {
    LoopNest nest;
    MirStmt* store = nullptr;
    MirStmt* innermostBody = nullptr;
    std::size_t storeIndex = 0;
    bool hasFutureRead = false;
    bool hasDistanceOneRead = false;
    bool wavefrontSafe = false;
    std::size_t maximumWavefrontDistance = 0;
    int wavefrontTileSize = kAffineWavefrontTileSize;
    std::size_t wavefrontRingPlanes = 1;
};

bool wavefrontDependencies(const MirExpr* expression, const FillProof& fill,
                           const LoopNest& update,
                           std::size_t& maximumWavefrontDistance);

void inspectLoads(const MirExpr* expression, const FillProof& fill,
                  const LoopNest& update, bool& invalid,
                  bool& hasFutureRead, bool& hasDistanceOneRead) {
    if (!expression || invalid) return;
    if (expression->kind == MirExprKind::Load && expression->address &&
        expression->address->name == fill.array) {
        std::vector<std::int64_t> offsets;
        if (!affineOffsets(*expression->address, update, offsets) ||
            !inFilledDomain(fill, update, offsets)) {
            invalid = true;
            return;
        }
        const int direction = lexicographicDirection(offsets);
        hasFutureRead |= direction > 0;
        bool distanceOne = !offsets.empty() && offsets.back() == -1;
        for (std::size_t index = 0; index + 1 < offsets.size(); ++index) {
            distanceOne &= offsets[index] == 0;
        }
        hasDistanceOneRead |= distanceOne;
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            inspectLoads(index.get(), fill, update, invalid, hasFutureRead,
                         hasDistanceOneRead);
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        inspectLoads(operand.get(), fill, update, invalid, hasFutureRead,
                     hasDistanceOneRead);
    }
}

bool proveUpdate(MirStmt& statement, const FillProof& fill,
                 UpdateProof& proof) {
    if (!extractLoopNest(statement, proof.nest) ||
        !updateDomainInsideFill(fill, proof.nest) ||
        proof.nest.loops.size() < 2) {
        return false;
    }
    MirStmt& body = *proof.nest.loops.back()->body;
    if (body.kind != MirStmtKind::Block) return false;
    proof.innermostBody = &body;

    std::vector<MirStmt*> stores;
    bool nestedControl = false;
    collectStores(body, stores, nestedControl);
    if (nestedControl) return false;
    for (MirStmt* store : stores) {
        if (!store->address || store->address->name != fill.array) continue;
        if (proof.store || !currentAddress(*store->address, proof.nest.inductions) ||
            !store->expr || exprHasSideEffects(*store->expr)) {
            return false;
        }
        proof.store = store;
    }
    if (!proof.store) return false;
    if (!proof.store->address ||
        proof.store->address->type.scalar != ScalarKind::Int ||
        !proof.store->address->type.dims.empty()) {
        return false;
    }
    for (std::size_t index = 0; index < body.statements.size(); ++index) {
        if (body.statements[index].get() == proof.store) {
            proof.storeIndex = index;
            break;
        }
    }

    bool invalid = false;
    inspectLoads(proof.store->expr.get(), fill, proof.nest, invalid,
                 proof.hasFutureRead, proof.hasDistanceOneRead);
    proof.wavefrontSafe = !invalid &&
                          wavefrontDependencies(proof.store->expr.get(), fill,
                                                proof.nest,
                                                proof.maximumWavefrontDistance);
    proof.wavefrontRingPlanes = 1;
    while (proof.wavefrontRingPlanes <= proof.maximumWavefrontDistance) {
        proof.wavefrontRingPlanes *= 2;
    }
    const std::size_t tiledLifetime =
        proof.maximumWavefrontDistance * proof.wavefrontTileSize;
    while (proof.wavefrontRingPlanes <= tiledLifetime) {
        proof.wavefrontRingPlanes *= 2;
    }
    return !invalid && proof.hasFutureRead;
}

void rewriteFutureLoads(MirExprPtr& expression, const FillProof& fill,
                        const LoopNest& update, const std::string& carry) {
    if (!expression) return;
    if (expression->kind == MirExprKind::Load && expression->address &&
        expression->address->name == fill.array) {
        std::vector<std::int64_t> offsets;
        if (affineOffsets(*expression->address, update, offsets)) {
            if (lexicographicDirection(offsets) > 0) {
                expression = cloneMirExpr(*fill.value);
                return;
            }
            bool distanceOne = !offsets.empty() && offsets.back() == -1;
            for (std::size_t index = 0; index + 1 < offsets.size(); ++index) {
                distanceOne &= offsets[index] == 0;
            }
            if (distanceOne && !carry.empty()) {
                expression = makeScalarLoad(expression->loc, carry, expression->type);
                return;
            }
        }
    }
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            rewriteFutureLoads(index, fill, update, carry);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        rewriteFutureLoads(operand, fill, update, carry);
    }
}

bool wavefrontDependencies(const MirExpr* expression, const FillProof& fill,
                           const LoopNest& update,
                           std::size_t& maximumWavefrontDistance) {
    if (!expression) return true;
    if (expression->kind == MirExprKind::Load && expression->address &&
        expression->address->name == fill.array) {
        std::vector<std::int64_t> offsets;
        if (!affineOffsets(*expression->address, update, offsets) ||
            offsets.size() < 2) {
            return false;
        }
        if (lexicographicDirection(offsets) > 0) return true;
        const std::int64_t wavefrontDistance = offsets[0] + offsets[1];
        if (wavefrontDistance > 0) return false;
        maximumWavefrontDistance = std::max(
            maximumWavefrontDistance,
            static_cast<std::size_t>(-wavefrontDistance));
        if (wavefrontDistance == 0) {
            if (offsets[0] != 0 || offsets[1] != 0) return false;
            std::vector<std::int64_t> inner(offsets.begin() + 2, offsets.end());
            if (inner.empty() || lexicographicDirection(inner) >= 0) return false;
        }
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (!wavefrontDependencies(index.get(), fill, update,
                                       maximumWavefrontDistance)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (!wavefrontDependencies(operand.get(), fill, update,
                                   maximumWavefrontDistance)) {
            return false;
        }
    }
    return true;
}

std::string freshName(const std::set<std::string>& used,
                      const std::string& base) {
    if (used.count(base) == 0) return base;
    for (std::size_t suffix = 1;; ++suffix) {
        std::string candidate = base + "_" + std::to_string(suffix);
        if (used.count(candidate) == 0) return candidate;
    }
}

MirExprPtr loadFromAddress(std::unique_ptr<MirAddress> address) {
    auto result = std::make_unique<MirExpr>();
    result->kind = MirExprKind::Load;
    result->loc = address->loc;
    result->type = address->type;
    result->address = std::move(address);
    return result;
}

void renameExpr(MirExprPtr& expression,
                const std::unordered_map<std::string, std::string>& names);

void renameAddress(MirAddress& address,
                   const std::unordered_map<std::string, std::string>& names) {
    if (address.indices.empty()) {
        auto found = names.find(address.name);
        if (found != names.end()) address.name = found->second;
    }
    for (MirExprPtr& index : address.indices) renameExpr(index, names);
}

void renameExpr(MirExprPtr& expression,
                const std::unordered_map<std::string, std::string>& names) {
    if (!expression) return;
    if (expression->address) renameAddress(*expression->address, names);
    for (MirExprPtr& operand : expression->operands) renameExpr(operand, names);
}

void renameStmt(MirStmt& statement,
                const std::unordered_map<std::string, std::string>& names) {
    if (statement.kind == MirStmtKind::Local) {
        auto found = names.find(statement.local.name);
        if (found != names.end()) statement.local.name = found->second;
    }
    if (statement.address) renameAddress(*statement.address, names);
    if (statement.sourceAddress) renameAddress(*statement.sourceAddress, names);
    if (statement.coefficientAddress) {
        renameAddress(*statement.coefficientAddress, names);
    }
    renameExpr(statement.expr, names);
    renameExpr(statement.secondaryExpr, names);
    renameExpr(statement.condition, names);
    for (MirExprPtr& operand : statement.operands) renameExpr(operand, names);
    if (statement.local.init && statement.local.init->expr) {
        renameExpr(statement.local.init->expr, names);
    }
    if (statement.thenStmt) renameStmt(*statement.thenStmt, names);
    if (statement.elseStmt) renameStmt(*statement.elseStmt, names);
    if (statement.body) renameStmt(*statement.body, names);
    for (MirStmtPtr& child : statement.statements) renameStmt(*child, names);
    for (const char* key : {"induction", "parallel_reductions",
                            "parallel_private", "partition_recurrence_state"}) {
        auto metadata = statement.metadata.find(key);
        if (metadata == statement.metadata.end()) continue;
        auto found = names.find(metadata->second);
        if (found != names.end()) metadata->second = found->second;
    }
}

bool unitLatch(const MirStmt& statement, const std::string& induction) {
    return statement.kind == MirStmtKind::Store &&
           isScalarAddressOf(statement.address.get(), induction) &&
           matchCommutativeLoadConstBinary(statement.expr.get(), "+", induction,
                                           1);
}

MirExprPtr tripCount(SourceLocation loc, const MirExpr& upper,
                     std::int64_t lower) {
    if (lower == 0) return cloneMirExpr(upper);
    return makeBinaryExpr(loc, "-", cloneMirExpr(upper),
                          makeIntConst(loc, lower));
}

MirExprPtr tileCount(SourceLocation loc, const MirExpr& trip, int tileSize) {
    return makeBinaryExpr(
        loc, "/",
        makeBinaryExpr(loc, "+", cloneMirExpr(trip),
                       makeIntConst(loc, tileSize - 1)),
        makeIntConst(loc, tileSize));
}

const MirExpr* findArrayLoad(const MirExpr* expression,
                             const std::string& array) {
    if (!expression) return nullptr;
    if (expression->kind == MirExprKind::Load && expression->address &&
        expression->address->name == array) {
        return expression;
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (const MirExpr* found = findArrayLoad(index.get(), array)) {
                return found;
            }
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (const MirExpr* found = findArrayLoad(operand.get(), array)) {
            return found;
        }
    }
    return nullptr;
}

const MirExpr* findArrayLoad(const MirStmt& statement,
                             const std::string& array) {
    auto findInAddress = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return static_cast<const MirExpr*>(nullptr);
        for (const MirExprPtr& index : address->indices) {
            if (const MirExpr* found = findArrayLoad(index.get(), array)) {
                return found;
            }
        }
        return static_cast<const MirExpr*>(nullptr);
    };
    if (const MirExpr* found = findInAddress(statement.address)) return found;
    if (const MirExpr* found = findInAddress(statement.sourceAddress)) return found;
    if (const MirExpr* found = findInAddress(statement.coefficientAddress)) return found;
    if (const MirExpr* found = findArrayLoad(statement.expr.get(), array)) return found;
    if (const MirExpr* found = findArrayLoad(statement.secondaryExpr.get(), array)) {
        return found;
    }
    if (const MirExpr* found = findArrayLoad(statement.condition.get(), array)) return found;
    if (statement.local.init && statement.local.init->expr) {
        if (const MirExpr* found = findArrayLoad(statement.local.init->expr.get(), array)) {
            return found;
        }
    }
    for (const MirExprPtr& operand : statement.operands) {
        if (const MirExpr* found = findArrayLoad(operand.get(), array)) return found;
    }
    if (statement.thenStmt) {
        if (const MirExpr* found = findArrayLoad(*statement.thenStmt, array)) return found;
    }
    if (statement.elseStmt) {
        if (const MirExpr* found = findArrayLoad(*statement.elseStmt, array)) return found;
    }
    if (statement.body) {
        if (const MirExpr* found = findArrayLoad(*statement.body, array)) return found;
    }
    for (const MirStmtPtr& child : statement.statements) {
        if (const MirExpr* found = findArrayLoad(*child, array)) return found;
    }
    return nullptr;
}

MirStmtPtr makeWavefrontSnapshotCopy(
    const MirStmt& snapshot, const std::string& ring,
    const std::string& second,
    const std::unordered_map<std::string, std::string>& renamed) {
    const MirExpr* source = findArrayLoad(snapshot, ring);
    if (!source || !source->address || source->address->indices.size() < 2 ||
        !snapshot.condition) {
        return nullptr;
    }
    MirExprPtr rowIndex = cloneMirExpr(*source->address->indices[1]);
    MirStmtPtr copy = cloneMirStmt(snapshot);
    renameExpr(rowIndex, renamed);
    renameStmt(*copy, renamed);
    copy->condition = makeBinaryExpr(
        copy->loc, "&&", std::move(copy->condition),
        makeBinaryExpr(copy->loc, "==",
                       makeScalarLoad(copy->loc, second, Type::intType()),
                       std::move(rowIndex)));
    copy->metadata["wavefront_snapshot"] = "row-complete";
    return copy;
}

MirStmtPtr makeWavefrontSweep(MirFunction& function,
                              const UpdateProof& update) {
    if (update.nest.loops.size() != 3 || !update.wavefrontSafe) {
        return nullptr;
    }
    MirStmt& rowLoop = *update.nest.loops[1];
    if (!rowLoop.body || rowLoop.body->kind != MirStmtKind::Block) return nullptr;
    int tileSize = update.wavefrontTileSize;
    auto tileMetadata =
        update.nest.loops.front()->metadata.find("wavefront_tile_size");
    if (tileMetadata != update.nest.loops.front()->metadata.end()) {
        tileSize = static_cast<int>(parseInt(tileMetadata->second));
    }
    if (tileSize <= 0 || (tileSize & (tileSize - 1)) != 0 ||
        tileSize > kAffineWavefrontTileSize) {
        return nullptr;
    }

    std::set<std::string> used;
    collectFunctionLocalNames(*function.body, used);
    const std::string wave = freshName(used, "__macrohard_wavefront");
    used.insert(wave);
    const std::string task = freshName(used, "__macrohard_wavefront_task");
    used.insert(task);
    const std::string first = freshName(used, "__macrohard_wavefront_first");
    used.insert(first);
    const std::string second = freshName(used, "__macrohard_wavefront_second");
    used.insert(second);
    const std::string inner = freshName(used, "__macrohard_wavefront_inner");

    const SourceLocation loc = update.nest.loops.front()->loc;
    const std::int64_t firstLower = update.nest.lowers[0];
    const std::int64_t secondLower = update.nest.lowers[1];
    MirExprPtr firstTrip =
        tripCount(loc, *update.nest.uppers[0], firstLower);
    MirExprPtr secondTrip =
        tripCount(loc, *update.nest.uppers[1], secondLower);
    MirExprPtr thirdTrip = tripCount(loc, *update.nest.uppers[2],
                                     update.nest.lowers[2]);
    MirExprPtr firstTileTrip = tileCount(loc, *firstTrip, tileSize);
    MirExprPtr secondTileTrip = tileCount(loc, *secondTrip, tileSize);
    MirStmtPtr sequential = cloneMirStmt(*update.nest.loops.front());

    auto transformed = std::make_unique<MirStmt>();
    transformed->kind = MirStmtKind::Block;
    transformed->loc = loc;
    transformed->metadata["wavefront_sweep"] =
        "two-axis-affine-dependence";
    transformed->statements.push_back(makeInitializedScalarLocal(
        loc, wave, Type::intType(), makeIntConst(loc, 0)));

    auto waveLoop = std::make_unique<MirStmt>();
    waveLoop->kind = MirStmtKind::While;
    waveLoop->loc = loc;
    waveLoop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, wave, Type::intType()),
        makeBinaryExpr(loc, "-",
                       makeBinaryExpr(loc, "+", cloneMirExpr(*firstTileTrip),
                                      cloneMirExpr(*secondTileTrip)),
                       makeIntConst(loc, 1)));
    waveLoop->metadata["canonical"] = "true";
    waveLoop->metadata["induction"] = wave;
    waveLoop->metadata["lower"] = "0";
    waveLoop->metadata["upper"] = exprSummary(*waveLoop->condition->operands[1]);
    waveLoop->metadata["step"] = "1";
    waveLoop->metadata["bound_op"] = "<";
    waveLoop->metadata["wavefront_sweep"] = "outer";
    waveLoop->body = std::make_unique<MirStmt>();
    waveLoop->body->kind = MirStmtKind::Block;
    waveLoop->body->loc = loc;
    waveLoop->body->statements.push_back(makeInitializedScalarLocal(
        loc, task, Type::intType(), makeIntConst(loc, 0)));

    auto taskLoop = std::make_unique<MirStmt>();
    taskLoop->kind = MirStmtKind::While;
    taskLoop->loc = loc;
    taskLoop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, task, Type::intType()),
        cloneMirExpr(*firstTileTrip));
    taskLoop->metadata["canonical"] = "true";
    taskLoop->metadata["induction"] = task;
    taskLoop->metadata["lower"] = "0";
    taskLoop->metadata["upper"] = exprSummary(*firstTileTrip);
    taskLoop->metadata["step"] = "1";
    taskLoop->metadata["bound_op"] = "<";
    taskLoop->metadata["parallel_wavefront_proof"] =
        "affine-distance-negative";
    taskLoop->metadata["parallel_wavefront_barrier"] = "true";
    taskLoop->metadata["parallel_barrier_wait"] = "cooperative";
    taskLoop->metadata["parallel_wavefront_tile"] =
        std::to_string(tileSize);
    taskLoop->metadata["parallel_threads"] =
        std::to_string(kBarrierParallelThreadCount);
    taskLoop->body = std::make_unique<MirStmt>();
    taskLoop->body->kind = MirStmtKind::Block;
    taskLoop->body->loc = loc;
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(loc, first, Type::intType()));
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(loc, second, Type::intType()));
    taskLoop->body->statements.push_back(
        makeUninitializedLocal(loc, inner, Type::intType()));
    taskLoop->body->statements.push_back(makeScalarStore(
        loc, first, Type::intType(),
        makeBinaryExpr(
            loc, "+",
            makeBinaryExpr(loc, "*",
                           makeScalarLoad(loc, task, Type::intType()),
                           makeIntConst(loc, tileSize)),
            makeIntConst(loc, firstLower))));
    taskLoop->body->statements.push_back(makeScalarStore(
        loc, second, Type::intType(),
        makeBinaryExpr(
            loc, "+",
            makeBinaryExpr(
                loc, "*",
                makeBinaryExpr(loc, "-",
                               makeScalarLoad(loc, wave, Type::intType()),
                               makeScalarLoad(loc, task, Type::intType())),
                makeIntConst(loc, tileSize)),
            makeIntConst(loc, secondLower))));

    auto row = std::make_unique<MirStmt>();
    row->kind = MirStmtKind::Block;
    row->loc = loc;
    const std::unordered_map<std::string, std::string> renamed = {
        {update.nest.inductions[0], first},
        {update.nest.inductions[1], second},
        {update.nest.inductions[2], inner}};
    for (const MirStmtPtr& statement : rowLoop.body->statements) {
        if (!statement || unitLatch(*statement, update.nest.inductions[1])) continue;
        MirStmtPtr cloned = cloneMirStmt(*statement);
        renameStmt(*cloned, renamed);
        row->statements.push_back(std::move(cloned));
    }
    const std::string ring =
        update.nest.loops.front()->metadata["affine_ring"];
    if (!ring.empty()) {
        for (const MirStmtPtr& statement :
             update.nest.loops.front()->body->statements) {
            if (!statement ||
                !metadataIs(*statement, "affine_array_contraction",
                            "snapshot-copy")) {
                continue;
            }
            MirStmtPtr copy = makeWavefrontSnapshotCopy(
                *statement, ring, second, renamed);
            if (!copy) return nullptr;
            row->statements.push_back(std::move(copy));
        }
    }
    auto secondLoop = std::make_unique<MirStmt>();
    secondLoop->kind = MirStmtKind::While;
    secondLoop->loc = loc;
    secondLoop->condition = makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, second, Type::intType()),
                       cloneMirExpr(*update.nest.uppers[1])),
        makeBinaryExpr(
            loc, "<", makeScalarLoad(loc, second, Type::intType()),
            makeBinaryExpr(
                loc, "+",
                makeBinaryExpr(
                    loc, "+",
                    makeBinaryExpr(
                        loc, "*",
                        makeBinaryExpr(
                            loc, "-",
                            makeScalarLoad(loc, wave, Type::intType()),
                            makeScalarLoad(loc, task, Type::intType())),
                        makeIntConst(loc, tileSize)),
                    makeIntConst(loc, secondLower)),
                makeIntConst(loc, tileSize))));
    secondLoop->metadata["canonical"] = "true";
    secondLoop->metadata["induction"] = second;
    secondLoop->metadata["step"] = "1";
    secondLoop->metadata["bound_op"] = "<";
    secondLoop->body = std::move(row);
    secondLoop->body->statements.push_back(makeScalarStore(
        loc, second, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, second, Type::intType()),
                       makeIntConst(loc, 1))));

    auto firstLoop = std::make_unique<MirStmt>();
    firstLoop->kind = MirStmtKind::While;
    firstLoop->loc = loc;
    firstLoop->condition = makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, first, Type::intType()),
                       cloneMirExpr(*update.nest.uppers[0])),
        makeBinaryExpr(
            loc, "<", makeScalarLoad(loc, first, Type::intType()),
            makeBinaryExpr(
                loc, "+",
                makeBinaryExpr(
                    loc, "+",
                    makeBinaryExpr(loc, "*",
                                   makeScalarLoad(loc, task, Type::intType()),
                                   makeIntConst(loc, tileSize)),
                    makeIntConst(loc, firstLower)),
                makeIntConst(loc, tileSize))));
    firstLoop->metadata["canonical"] = "true";
    firstLoop->metadata["induction"] = first;
    firstLoop->metadata["step"] = "1";
    firstLoop->metadata["bound_op"] = "<";
    firstLoop->body = std::make_unique<MirStmt>();
    firstLoop->body->kind = MirStmtKind::Block;
    firstLoop->body->loc = loc;
    firstLoop->body->statements.push_back(makeScalarStore(
        loc, second, Type::intType(),
        makeBinaryExpr(
            loc, "+",
            makeBinaryExpr(
                loc, "*",
                makeBinaryExpr(loc, "-",
                               makeScalarLoad(loc, wave, Type::intType()),
                               makeScalarLoad(loc, task, Type::intType())),
                makeIntConst(loc, tileSize)),
            makeIntConst(loc, secondLower))));
    firstLoop->body->statements.push_back(std::move(secondLoop));
    firstLoop->body->statements.push_back(makeScalarStore(
        loc, first, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, first, Type::intType()),
                       makeIntConst(loc, 1))));

    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = loc;
    guard->condition = makeBinaryExpr(
        loc, "&&",
        makeBinaryExpr(loc, ">=", makeScalarLoad(loc, second, Type::intType()),
                       makeIntConst(loc, secondLower)),
        makeBinaryExpr(loc, "<", makeScalarLoad(loc, second, Type::intType()),
                       cloneMirExpr(*update.nest.uppers[1])));
    guard->thenStmt = std::move(firstLoop);
    taskLoop->body->statements.push_back(std::move(guard));
    taskLoop->body->statements.push_back(makeScalarStore(
        loc, task, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, task, Type::intType()),
                       makeIntConst(loc, 1))));
    waveLoop->body->statements.push_back(std::move(taskLoop));
    waveLoop->body->statements.push_back(makeScalarStore(
        loc, wave, Type::intType(),
        makeBinaryExpr(loc, "+", makeScalarLoad(loc, wave, Type::intType()),
                       makeIntConst(loc, 1))));
    transformed->statements.push_back(std::move(waveLoop));

    for (std::size_t dimension = 0; dimension < 3; ++dimension) {
        transformed->statements.push_back(makeScalarStore(
            loc, update.nest.inductions[dimension], Type::intType(),
            cloneMirExpr(*update.nest.uppers[dimension])));
    }
    MirExprPtr nonempty = makeBinaryExpr(
        loc, ">", cloneMirExpr(*firstTrip), makeIntConst(loc, 0));
    nonempty = makeBinaryExpr(
        loc, "&&", std::move(nonempty),
        makeBinaryExpr(loc, ">", cloneMirExpr(*secondTrip),
                       makeIntConst(loc, 0)));
    nonempty = makeBinaryExpr(
        loc, "&&", std::move(nonempty),
        makeBinaryExpr(loc, ">", std::move(thirdTrip),
                       makeIntConst(loc, 0)));
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loc;
    version->condition = std::move(nonempty);
    version->thenStmt = std::move(transformed);
    version->elseStmt = std::move(sequential);
    version->metadata["wavefront_sweep"] = "nonempty-domain-version";
    return version;
}

bool transformUpdate(MirFunction& function, const FillProof& fill,
                     UpdateProof& update) {
    std::set<std::string> used;
    collectFunctionLocalNames(*function.body, used);
    std::string carry;
    std::string next;
    if (update.hasDistanceOneRead) {
        carry = freshName(used, "__macrohard_sweep_carry");
        used.insert(carry);
        next = freshName(used, "__macrohard_sweep_next");
    }

    std::unique_ptr<MirAddress> boundary;
    if (!carry.empty()) {
        boundary = cloneMirAddress(*update.store->address);
        boundary->indices.back() = makeBinaryExpr(
            update.store->loc, "-",
            makeScalarLoad(update.store->loc, update.nest.inductions.back(),
                           Type::intType()),
            makeIntConst(update.store->loc, 1));
    }
    rewriteFutureLoads(update.store->expr, fill, update.nest, carry);

    if (!carry.empty()) {
        MirStmt* parent = update.nest.parents.back();
        const std::size_t loopIndex = update.nest.parentIndices.back();
        parent->statements.insert(
            parent->statements.begin() + static_cast<std::ptrdiff_t>(loopIndex),
            makeInitializedScalarLocal(update.store->loc, carry, Type::intType(),
                                       loadFromAddress(std::move(boundary))));
        parent->statements.insert(
            parent->statements.begin() + static_cast<std::ptrdiff_t>(loopIndex + 1),
            makeUninitializedLocal(update.store->loc, next, Type::intType()));

        MirExprPtr value = std::move(update.store->expr);
        update.store->expr = makeScalarLoad(update.store->loc, next, Type::intType());
        update.innermostBody->statements.insert(
            update.innermostBody->statements.begin() +
                static_cast<std::ptrdiff_t>(update.storeIndex),
            makeScalarStore(update.store->loc, next, Type::intType(),
                            std::move(value)));
        update.innermostBody->statements.insert(
            update.innermostBody->statements.begin() +
                static_cast<std::ptrdiff_t>(update.storeIndex + 2),
            makeScalarStore(update.store->loc, carry, Type::intType(),
                            makeScalarLoad(update.store->loc, next,
                                           Type::intType())));
    }
    update.nest.loops.front()->metadata["lexicographic_sweep_forward"] =
        carry.empty() ? "future-initial-values" : "future-values-and-distance-one";
    if (update.wavefrontSafe &&
        update.nest.loops.front()->metadata["wavefront_requested"] == "true") {
        update.nest.loops.front()->metadata["wavefront_ring_planes"] =
            std::to_string(update.wavefrontRingPlanes);
        update.nest.loops.front()->metadata["wavefront_max_distance"] =
            std::to_string(update.maximumWavefrontDistance);
        update.nest.loops.front()->metadata["wavefront_tile_size"] =
            std::to_string(update.wavefrontTileSize);
    }
    return true;
}

bool interveningStatementsSafe(const MirStmt& block, std::size_t first,
                               std::size_t second,
                               const std::string& array) {
    for (std::size_t index = first + 1; index < second; ++index) {
        const MirStmtPtr& statement = block.statements[index];
        if (!statement || stmtHasCall(*statement)) return false;
        std::set<std::string> reads;
        std::set<std::string> writes;
        collectStmtReadsWrites(*statement, reads, writes);
        if (writes.count(array) != 0) return false;
    }
    return true;
}

bool transformFunction(MirFunction& function, bool enableWavefront) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return false;
    MirStmt& block = *function.body;
    bool changed = false;
    for (std::size_t fillIndex = 0; fillIndex < block.statements.size();
         ++fillIndex) {
        if (!block.statements[fillIndex]) continue;
        FillProof fill;
        if (!proveConstantFill(*block.statements[fillIndex], fill)) continue;
        for (std::size_t updateIndex = fillIndex + 1;
             updateIndex < block.statements.size(); ++updateIndex) {
            if (!block.statements[updateIndex] ||
                !interveningStatementsSafe(block, fillIndex, updateIndex,
                                           fill.array)) {
                continue;
            }
            UpdateProof update;
            if (!proveUpdate(*block.statements[updateIndex], fill, update)) continue;
            if (enableWavefront) {
                if (!update.wavefrontSafe) continue;
                update.nest.loops.front()->metadata["wavefront_requested"] =
                    "true";
                update.nest.loops.front()->metadata["wavefront_ring_planes"] =
                    std::to_string(update.wavefrontRingPlanes);
                update.nest.loops.front()->metadata["wavefront_max_distance"] =
                    std::to_string(update.maximumWavefrontDistance);
                update.nest.loops.front()->metadata["wavefront_tile_size"] =
                    std::to_string(update.wavefrontTileSize);
                function.metadata["wavefront_candidate"] =
                    "two-axis-affine-dependence";
                changed = true;
            } else {
                changed |= transformUpdate(function, fill, update);
            }
            break;
        }
    }
    if (changed) {
        function.metadata["lexicographic_sweep_forward"] =
            "affine-dominating-fill-proof";
    }
    return changed;
}

bool transformContractedFunction(MirFunction& function) {
    if (!function.body || function.body->kind != MirStmtKind::Block) return false;
    for (MirStmtPtr& statement : function.body->statements) {
        if (!statement ||
            !metadataIs(*statement, "affine_array_contraction",
                        "lexicographic-ring") ||
            !metadataIs(*statement, "wavefront_requested", "true")) {
            continue;
        }
        UpdateProof update;
        if (!extractLoopNest(*statement, update.nest) ||
            update.nest.loops.size() != 3) {
            continue;
        }
        update.wavefrontSafe = true;
        MirStmtPtr wavefront = makeWavefrontSweep(function, update);
        if (!wavefront) continue;
        statement = std::move(wavefront);
        function.metadata["wavefront_sweep"] =
            "two-axis-affine-ring";
        return true;
    }
    return false;
}

}  // namespace

class LexicographicWavefrontPass final : public MirPass {
public:
    std::string name() const override { return "lexicographic-wavefront"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= transformContractedFunction(function);
            changed |= transformFunction(function, true);
        }
        return changed;
    }
};

class LexicographicSweepForwardPass final : public MirPass {
public:
    std::string name() const override { return "lexicographic-sweep-forward"; }

    bool run(MirModule& module) override {
        bool changed = false;
        for (MirFunction& function : module.functions) {
            changed |= transformFunction(function, false);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(LexicographicWavefrontPass)
MC_DEFINE_MIR_PASS_FACTORY(LexicographicSweepForwardPass)

}  // namespace mc::mir_detail

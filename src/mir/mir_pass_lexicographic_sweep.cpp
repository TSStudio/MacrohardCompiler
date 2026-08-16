#include "mir_pass_support.h"

#include "mir_affine_wavefront_schedule.h"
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
        statement.kind == MirStmtKind::If ||
        statement.kind == MirStmtKind::Break ||
        statement.kind == MirStmtKind::Continue ||
        statement.kind == MirStmtKind::Return) {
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
    if (!extractLoopNest(statement, proof.nest) || stmtHasCall(statement)) {
        return false;
    }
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
    bool hasInnermostUnitCarryRead = false;
    bool wavefrontSafe = false;
    AffineWavefrontSchedule wavefrontSchedule;
    std::vector<std::vector<std::int64_t>> dependences;
    std::size_t maximumWavefrontDistance = 0;
    int wavefrontTileSize = kAffineWavefrontTileSize;
    std::size_t wavefrontRingPlanes = 1;
};

bool collectWavefrontDependencies(
    const MirExpr* expression, const FillProof& fill, const LoopNest& update,
    std::vector<std::vector<std::int64_t>>& dependences);

void inspectLoads(const MirExpr* expression, const FillProof& fill,
                  const LoopNest& update, bool& invalid,
                  bool& hasFutureRead, bool& hasInnermostUnitCarryRead) {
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
        hasInnermostUnitCarryRead |= distanceOne;
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            inspectLoads(index.get(), fill, update, invalid, hasFutureRead,
                         hasInnermostUnitCarryRead);
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        inspectLoads(operand.get(), fill, update, invalid, hasFutureRead,
                     hasInnermostUnitCarryRead);
    }
}

bool unitLatch(const MirStmt& statement, const std::string& induction);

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
    std::set<std::string> privateScalars;
    collectDeclaredNames(body, privateScalars);
    for (MirStmt* store : stores) {
        if (!store->address) return false;
        if (!store->address->indices.empty()) {
            if (store != proof.store) return false;
            continue;
        }
        const std::string& target = store->address->name;
        if (privateScalars.count(target) != 0) continue;
        if (std::find(proof.nest.inductions.begin(),
                      proof.nest.inductions.end(), target) ==
                proof.nest.inductions.end() ||
            !unitLatch(*store, target)) {
            return false;
        }
    }
    if (stmtHasCall(body)) return false;
    for (std::size_t index = 0; index < body.statements.size(); ++index) {
        if (body.statements[index].get() == proof.store) {
            proof.storeIndex = index;
            break;
        }
    }

    bool invalid = false;
    inspectLoads(proof.store->expr.get(), fill, proof.nest, invalid,
                 proof.hasFutureRead, proof.hasInnermostUnitCarryRead);
    proof.wavefrontSafe =
        !invalid && collectWavefrontDependencies(proof.store->expr.get(), fill, proof.nest, proof.dependences) &&
        proveAffineWavefrontSchedule(proof.dependences,
                                     proof.nest.loops.size(),
                                     proof.wavefrontTileSize,
                                     proof.wavefrontSchedule);
    if (proof.wavefrontSafe) {
        proof.maximumWavefrontDistance =
            proof.wavefrontSchedule.maximumFrontierDistance;
        proof.wavefrontTileSize = proof.wavefrontSchedule.tileSize;
    }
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

bool collectWavefrontDependencies(
    const MirExpr* expression, const FillProof& fill, const LoopNest& update,
    std::vector<std::vector<std::int64_t>>& dependences) {
    if (!expression) return true;
    if (expression->kind == MirExprKind::Load && expression->address &&
        expression->address->name == fill.array) {
        std::vector<std::int64_t> offsets;
        if (!affineOffsets(*expression->address, update, offsets)) return false;
        dependences.push_back(std::move(offsets));
    }
    if (expression->address) {
        for (const MirExprPtr& index : expression->address->indices) {
            if (!collectWavefrontDependencies(index.get(), fill, update,
                                              dependences)) {
                return false;
            }
        }
    }
    for (const MirExprPtr& operand : expression->operands) {
        if (!collectWavefrontDependencies(operand.get(), fill, update,
                                          dependences)) {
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

void renameInit(MirInit& init,
                const std::unordered_map<std::string, std::string>& names) {
    renameExpr(init.expr, names);
    for (MirInitPtr& child : init.children) renameInit(*child, names);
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
    if (statement.local.init) renameInit(*statement.local.init, names);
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
        loc, "+",
        makeBinaryExpr(loc, "/", cloneMirExpr(trip),
                       makeIntConst(loc, tileSize)),
        makeBinaryExpr(
            loc, "!=",
            makeBinaryExpr(loc, "%", cloneMirExpr(trip),
                           makeIntConst(loc, tileSize)),
            makeIntConst(loc, 0)));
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

const MirExpr* findArrayLoad(const MirInit* init, const std::string& array) {
    if (!init) return nullptr;
    if (const MirExpr* found = findArrayLoad(init->expr.get(), array)) {
        return found;
    }
    for (const MirInitPtr& child : init->children) {
        if (const MirExpr* found = findArrayLoad(child.get(), array)) {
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
    if (const MirExpr* found = findArrayLoad(statement.local.init.get(), array)) {
        return found;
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

bool supportsContractedRowMaterialization(
    const AffineWavefrontSchedule& schedule) {
    // This limits the ring/snapshot layout, not affine schedule legality.
    return schedule.axes.size() == 2 && schedule.axes[0] == 0 &&
           schedule.axes[1] == 1 && schedule.weights.size() == 2;
}

void writeWavefrontScheduleMetadata(MirStmt& loop,
                                    const UpdateProof& update) {
    loop.metadata["affine_wavefront_schedule"] = "positive-affine-form";
    loop.metadata["wavefront_axes"] =
        encodeWavefrontAxes(update.wavefrontSchedule);
    loop.metadata["wavefront_weights"] =
        encodeWavefrontWeights(update.wavefrontSchedule);
    loop.metadata["wavefront_max_distance"] =
        std::to_string(update.maximumWavefrontDistance);
    loop.metadata["wavefront_tile_size"] =
        std::to_string(update.wavefrontTileSize);
}

bool parseUnsignedList(const std::string& text,
                       std::vector<std::size_t>& values) {
    std::istringstream stream(text);
    std::string item;
    while (std::getline(stream, item, ',')) {
        std::int64_t value = 0;
        if (!parseExactInt(item, value) || value < 0) return false;
        values.push_back(static_cast<std::size_t>(value));
    }
    return !values.empty();
}

bool parseSignedList(const std::string& text,
                     std::vector<std::int64_t>& values) {
    std::istringstream stream(text);
    std::string item;
    while (std::getline(stream, item, ',')) {
        std::int64_t value = 0;
        if (!parseExactInt(item, value) || value <= 0) return false;
        values.push_back(value);
    }
    return !values.empty();
}

bool readWavefrontScheduleMetadata(const MirStmt& loop,
                                   AffineWavefrontSchedule& schedule) {
    auto axes = loop.metadata.find("wavefront_axes");
    auto weights = loop.metadata.find("wavefront_weights");
    auto tile = loop.metadata.find("wavefront_tile_size");
    if (axes == loop.metadata.end() || weights == loop.metadata.end() ||
        tile == loop.metadata.end() ||
        !parseUnsignedList(axes->second, schedule.axes) ||
        !parseSignedList(weights->second, schedule.weights) ||
        schedule.axes.size() != schedule.weights.size()) {
        return false;
    }
    std::int64_t tileSize = 0;
    if (!parseExactInt(tile->second, tileSize) || tileSize <= 0) return false;
    schedule.tileSize = static_cast<int>(tileSize);
    auto distance = loop.metadata.find("wavefront_max_distance");
    std::int64_t maximumDistance = 0;
    if (distance != loop.metadata.end() &&
        (!parseExactInt(distance->second, maximumDistance) ||
         maximumDistance < 0)) {
        return false;
    }
    schedule.maximumFrontierDistance =
        static_cast<std::size_t>(maximumDistance);
    return true;
}

void seedUsedNames(const MirFunction& function,
                   const std::set<std::string>& reserved,
                   std::set<std::string>& used) {
    used = reserved;
    for (const ParameterInfo& parameter : function.params) {
        used.insert(parameter.name);
    }
    if (function.body) collectFunctionLocalNames(*function.body, used);
}

MirStmtPtr makeContractedRowWavefrontSweep(MirFunction& function,
                                           const UpdateProof& update,
                                           const std::set<std::string>& reserved) {
    if (update.nest.loops.size() < 2 || !update.wavefrontSafe ||
        !supportsContractedRowMaterialization(update.wavefrontSchedule)) {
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
    seedUsedNames(function, reserved, used);
    const std::string wave = freshName(used, "__macrohard_wavefront");
    used.insert(wave);
    const std::string task = freshName(used, "__macrohard_wavefront_task");
    used.insert(task);
    const std::string first = freshName(used, "__macrohard_wavefront_first");
    used.insert(first);
    const std::string second = freshName(used, "__macrohard_wavefront_second");
    used.insert(second);
    std::vector<std::string> innerNames;
    for (std::size_t dimension = 2; dimension < update.nest.loops.size();
         ++dimension) {
        const std::string base =
            dimension == 2
                ? "__macrohard_wavefront_inner"
                : "__macrohard_wavefront_inner_" +
                      std::to_string(dimension - 1);
        std::string name = freshName(used, base);
        used.insert(name);
        innerNames.push_back(std::move(name));
    }

    const SourceLocation loc = update.nest.loops.front()->loc;
    const std::int64_t firstLower = update.nest.lowers[0];
    const std::int64_t secondLower = update.nest.lowers[1];
    MirExprPtr firstTrip =
        tripCount(loc, *update.nest.uppers[0], firstLower);
    MirExprPtr secondTrip =
        tripCount(loc, *update.nest.uppers[1], secondLower);
    std::vector<MirExprPtr> innerTrips;
    for (std::size_t dimension = 2; dimension < update.nest.loops.size();
         ++dimension) {
        innerTrips.push_back(tripCount(loc, *update.nest.uppers[dimension],
                                       update.nest.lowers[dimension]));
    }
    MirExprPtr firstTileTrip = tileCount(loc, *firstTrip, tileSize);
    MirExprPtr secondTileTrip = tileCount(loc, *secondTrip, tileSize);
    const std::int64_t firstWeight = update.wavefrontSchedule.weights[0];
    const std::int64_t secondWeight = update.wavefrontSchedule.weights[1];
    const bool unitWeights = firstWeight == 1 && secondWeight == 1;
    auto secondTileOrdinal = [&]() -> MirExprPtr {
        MirExprPtr numerator = makeBinaryExpr(
            loc, "-", makeScalarLoad(loc, wave, Type::intType()),
            firstWeight == 1
                ? makeScalarLoad(loc, task, Type::intType())
                : makeBinaryExpr(
                      loc, "*", makeScalarLoad(loc, task, Type::intType()),
                      makeIntConst(loc, firstWeight)));
        if (secondWeight == 1) return numerator;
        return makeBinaryExpr(loc, "/", std::move(numerator),
                              makeIntConst(loc, secondWeight));
    };
    auto secondTileNumerator = [&]() -> MirExprPtr {
        return makeBinaryExpr(
            loc, "-", makeScalarLoad(loc, wave, Type::intType()),
            firstWeight == 1
                ? makeScalarLoad(loc, task, Type::intType())
                : makeBinaryExpr(
                      loc, "*", makeScalarLoad(loc, task, Type::intType()),
                      makeIntConst(loc, firstWeight)));
    };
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
    MirExprPtr waveCount;
    if (unitWeights) {
        waveCount = makeBinaryExpr(
            loc, "-",
            makeBinaryExpr(loc, "+", cloneMirExpr(*firstTileTrip),
                           cloneMirExpr(*secondTileTrip)),
            makeIntConst(loc, 1));
    } else {
        waveCount = makeBinaryExpr(
            loc, "+",
            makeBinaryExpr(
                loc, "+",
                makeBinaryExpr(
                    loc, "*",
                    makeBinaryExpr(loc, "-", cloneMirExpr(*firstTileTrip),
                                   makeIntConst(loc, 1)),
                    makeIntConst(loc, firstWeight)),
                makeBinaryExpr(
                    loc, "*",
                    makeBinaryExpr(loc, "-", cloneMirExpr(*secondTileTrip),
                                   makeIntConst(loc, 1)),
                    makeIntConst(loc, secondWeight))),
            makeIntConst(loc, 1));
    }
    waveLoop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, wave, Type::intType()),
        std::move(waveCount));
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
    for (const std::string& inner : innerNames) {
        taskLoop->body->statements.push_back(
            makeUninitializedLocal(loc, inner, Type::intType()));
    }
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
            makeBinaryExpr(loc, "*", secondTileOrdinal(),
                           makeIntConst(loc, tileSize)),
            makeIntConst(loc, secondLower))));

    auto row = std::make_unique<MirStmt>();
    row->kind = MirStmtKind::Block;
    row->loc = loc;
    std::unordered_map<std::string, std::string> renamed = {
        {update.nest.inductions[0], first},
        {update.nest.inductions[1], second}};
    for (std::size_t dimension = 2; dimension < update.nest.loops.size();
         ++dimension) {
        renamed.emplace(update.nest.inductions[dimension],
                        innerNames[dimension - 2]);
    }
    for (const MirStmtPtr& statement : rowLoop.body->statements) {
        if (!statement || unitLatch(*statement, update.nest.inductions[1])) continue;
        MirStmtPtr cloned = cloneMirStmt(*statement);
        renameStmt(*cloned, renamed);
        row->statements.push_back(std::move(cloned));
    }
    const std::string ring =
        update.nest.loops.front()->metadata["affine_ring"];
    std::vector<MirStmtPtr> deferredSnapshots;
    if (!ring.empty()) {
        for (const MirStmtPtr& statement :
             update.nest.loops.front()->body->statements) {
            if (!statement ||
                !metadataIs(*statement, "affine_array_contraction",
                            "snapshot-copy")) {
                continue;
            }
            if (update.nest.loops.size() == 2) {
                MirStmtPtr copy = cloneMirStmt(*statement);
                renameStmt(*copy, renamed);
                copy->metadata["wavefront_snapshot"] =
                    "outer-axis-complete";
                deferredSnapshots.push_back(std::move(copy));
            } else {
                MirStmtPtr copy = makeWavefrontSnapshotCopy(
                    *statement, ring, second, renamed);
                if (!copy) return nullptr;
                row->statements.push_back(std::move(copy));
            }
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
                        secondTileOrdinal(),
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
            makeBinaryExpr(loc, "*", secondTileOrdinal(),
                           makeIntConst(loc, tileSize)),
            makeIntConst(loc, secondLower))));
    firstLoop->body->statements.push_back(std::move(secondLoop));
    for (MirStmtPtr& snapshot : deferredSnapshots) {
        firstLoop->body->statements.push_back(std::move(snapshot));
    }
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
    if (!unitWeights) {
        MirExprPtr exactCoordinate = makeBinaryExpr(
            loc, "==",
            makeBinaryExpr(loc, "%", secondTileNumerator(),
                           makeIntConst(loc, secondWeight)),
            makeIntConst(loc, 0));
        MirExprPtr nonnegativeCoordinate = makeBinaryExpr(
            loc, ">=", secondTileNumerator(), makeIntConst(loc, 0));
        guard->condition = makeBinaryExpr(
            loc, "&&", std::move(nonnegativeCoordinate),
            makeBinaryExpr(loc, "&&", std::move(exactCoordinate),
                           std::move(guard->condition)));
    }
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

    for (std::size_t dimension = 0; dimension < update.nest.loops.size();
         ++dimension) {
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
    for (MirExprPtr& innerTrip : innerTrips) {
        nonempty = makeBinaryExpr(
            loc, "&&", std::move(nonempty),
            makeBinaryExpr(loc, ">", std::move(innerTrip),
                           makeIntConst(loc, 0)));
    }
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loc;
    version->condition = std::move(nonempty);
    version->thenStmt = std::move(transformed);
    version->elseStmt = std::move(sequential);
    version->metadata["wavefront_sweep"] = "nonempty-domain-version";
    return version;
}

bool exactCanonicalNestForReconstruction(const UpdateProof& update) {
    for (std::size_t dimension = 0;
         dimension + 1 < update.nest.loops.size(); ++dimension) {
        MirStmt& body = *update.nest.loops[dimension]->body;
        MirStmt* child = update.nest.loops[dimension + 1];
        bool foundChild = false;
        bool foundInitialization = false;
        for (const MirStmtPtr& statement : body.statements) {
            if (!statement) continue;
            if (statement.get() == child) {
                foundChild = true;
                continue;
            }
            if (unitLatch(*statement, update.nest.inductions[dimension])) {
                continue;
            }
            if (statement->kind == MirStmtKind::Store &&
                isScalarAddressOf(statement->address.get(),
                                  update.nest.inductions[dimension + 1]) &&
                statement->expr && isScalarConst(*statement->expr) &&
                intValue(*statement->expr) ==
                    update.nest.lowers[dimension + 1]) {
                foundInitialization = true;
                continue;
            }
            return false;
        }
        if (!foundChild || !foundInitialization) return false;
    }
    return true;
}

MirStmtPtr makeGeneralWavefrontSweep(MirFunction& function,
                                     const UpdateProof& update,
                                     const std::set<std::string>& reserved) {
    if (!update.wavefrontSafe || update.nest.loops.size() < 2 ||
        update.wavefrontSchedule.axes.size() < 2 ||
        update.wavefrontSchedule.axes.size() !=
            update.wavefrontSchedule.weights.size() ||
        !exactCanonicalNestForReconstruction(update)) {
        return nullptr;
    }

    const SourceLocation loc = update.nest.loops.front()->loc;
    const std::size_t rank = update.nest.loops.size();
    std::vector<bool> active(rank, false);
    for (std::size_t axis : update.wavefrontSchedule.axes) {
        if (axis >= rank || active[axis]) return nullptr;
        active[axis] = true;
    }

    std::set<std::string> used;
    seedUsedNames(function, reserved, used);
    const std::string wave = freshName(used, "__macrohard_affine_frontier");
    used.insert(wave);
    const std::string task = freshName(used, "__macrohard_affine_task");
    used.insert(task);
    const std::string remaining =
        freshName(used, "__macrohard_affine_remaining");
    used.insert(remaining);

    std::vector<std::string> privateInductions;
    for (std::size_t dimension = 0; dimension < rank; ++dimension) {
        std::string name = freshName(
            used, "__macrohard_affine_index_" + std::to_string(dimension));
        used.insert(name);
        privateInductions.push_back(std::move(name));
    }
    std::unordered_map<std::string, std::string> renamed;
    for (std::size_t dimension = 0; dimension < rank; ++dimension) {
        renamed.emplace(update.nest.inductions[dimension],
                        privateInductions[dimension]);
    }

    std::vector<MirExprPtr> trips;
    for (std::size_t dimension = 0; dimension < rank; ++dimension) {
        trips.push_back(tripCount(loc, *update.nest.uppers[dimension],
                                  update.nest.lowers[dimension]));
    }

    MirStmtPtr payload = std::make_unique<MirStmt>();
    payload->kind = MirStmtKind::Block;
    payload->loc = loc;
    for (const MirStmtPtr& statement :
         update.nest.loops.back()->body->statements) {
        if (!statement ||
            unitLatch(*statement, update.nest.inductions.back())) {
            continue;
        }
        MirStmtPtr clone = cloneMirStmt(*statement);
        renameStmt(*clone, renamed);
        payload->statements.push_back(std::move(clone));
    }

    MirStmtPtr pointNest = std::move(payload);
    for (std::size_t reversed = rank; reversed-- > 0;) {
        if (active[reversed]) continue;
        auto loop = std::make_unique<MirStmt>();
        loop->kind = MirStmtKind::While;
        loop->loc = loc;
        MirExprPtr upper = cloneMirExpr(*update.nest.uppers[reversed]);
        renameExpr(upper, renamed);
        loop->condition = makeBinaryExpr(
            loc, "<",
            makeScalarLoad(loc, privateInductions[reversed], Type::intType()),
            std::move(upper));
        loop->metadata["canonical"] = "true";
        loop->metadata["induction"] = privateInductions[reversed];
        loop->metadata["lower"] =
            std::to_string(update.nest.lowers[reversed]);
        loop->metadata["step"] = "1";
        loop->metadata["bound_op"] = "<";
        loop->body = std::move(pointNest);
        loop->body->statements.push_back(makeScalarStore(
            loc, privateInductions[reversed], Type::intType(),
            makeBinaryExpr(
                loc, "+",
                makeScalarLoad(loc, privateInductions[reversed],
                               Type::intType()),
                makeIntConst(loc, 1))));

        auto initialized = std::make_unique<MirStmt>();
        initialized->kind = MirStmtKind::Block;
        initialized->loc = loc;
        initialized->statements.push_back(makeScalarStore(
            loc, privateInductions[reversed], Type::intType(),
            makeIntConst(loc, update.nest.lowers[reversed])));
        initialized->statements.push_back(std::move(loop));
        pointNest = std::move(initialized);
    }

    auto transformed = std::make_unique<MirStmt>();
    transformed->kind = MirStmtKind::Block;
    transformed->loc = loc;
    transformed->metadata["wavefront_sweep"] =
        "schedule-driven-affine-dependence";
    transformed->metadata["wavefront_axes"] =
        encodeWavefrontAxes(update.wavefrontSchedule);
    transformed->metadata["wavefront_weights"] =
        encodeWavefrontWeights(update.wavefrontSchedule);
    transformed->statements.push_back(makeInitializedScalarLocal(
        loc, wave, Type::intType(), makeIntConst(loc, 0)));

    auto waveLoop = std::make_unique<MirStmt>();
    waveLoop->kind = MirStmtKind::While;
    waveLoop->loc = loc;
    MirExprPtr waveCount = makeIntConst(loc, 1);
    for (std::size_t index = 0;
         index < update.wavefrontSchedule.axes.size(); ++index) {
        const std::size_t axis = update.wavefrontSchedule.axes[index];
        waveCount = makeBinaryExpr(
            loc, "+", std::move(waveCount),
            makeBinaryExpr(
                loc, "*",
                makeBinaryExpr(loc, "-", cloneMirExpr(*trips[axis]),
                               makeIntConst(loc, 1)),
                makeIntConst(loc, update.wavefrontSchedule.weights[index])));
    }
    waveLoop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, wave, Type::intType()),
        std::move(waveCount));
    waveLoop->metadata["canonical"] = "true";
    waveLoop->metadata["induction"] = wave;
    waveLoop->metadata["lower"] = "0";
    waveLoop->metadata["step"] = "1";
    waveLoop->metadata["bound_op"] = "<";
    waveLoop->metadata["wavefront_sweep"] = "outer";
    waveLoop->body = std::make_unique<MirStmt>();
    waveLoop->body->kind = MirStmtKind::Block;
    waveLoop->body->loc = loc;
    waveLoop->body->statements.push_back(makeInitializedScalarLocal(
        loc, task, Type::intType(), makeIntConst(loc, 0)));

    const std::size_t derivedAxis = update.wavefrontSchedule.axes.back();
    MirExprPtr taskCount = makeIntConst(loc, 1);
    for (std::size_t index = 0;
         index + 1 < update.wavefrontSchedule.axes.size(); ++index) {
        taskCount = makeBinaryExpr(
            loc, "*", std::move(taskCount),
            cloneMirExpr(*trips[update.wavefrontSchedule.axes[index]]));
    }
    auto taskLoop = std::make_unique<MirStmt>();
    taskLoop->kind = MirStmtKind::While;
    taskLoop->loc = loc;
    taskLoop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, task, Type::intType()),
        cloneMirExpr(*taskCount));
    taskLoop->metadata["canonical"] = "true";
    taskLoop->metadata["induction"] = task;
    taskLoop->metadata["lower"] = "0";
    taskLoop->metadata["upper"] = exprSummary(*taskCount);
    taskLoop->metadata["step"] = "1";
    taskLoop->metadata["bound_op"] = "<";
    taskLoop->metadata["parallel_wavefront_proof"] =
        "affine-positive-form";
    taskLoop->metadata["parallel_wavefront_barrier"] = "true";
    taskLoop->metadata["parallel_barrier_wait"] = "cooperative";
    taskLoop->metadata["parallel_threads"] =
        std::to_string(kBarrierParallelThreadCount);
    taskLoop->body = std::make_unique<MirStmt>();
    taskLoop->body->kind = MirStmtKind::Block;
    taskLoop->body->loc = loc;
    for (const std::string& induction : privateInductions) {
        taskLoop->body->statements.push_back(
            makeUninitializedLocal(loc, induction, Type::intType()));
    }
    taskLoop->body->statements.push_back(makeInitializedScalarLocal(
        loc, remaining, Type::intType(),
        makeScalarLoad(loc, task, Type::intType())));

    MirExprPtr numerator = makeScalarLoad(loc, wave, Type::intType());
    for (std::size_t reversed = update.wavefrontSchedule.axes.size() - 1;
         reversed-- > 0;) {
        const std::size_t axis = update.wavefrontSchedule.axes[reversed];
        MirExprPtr ordinal = makeBinaryExpr(
            loc, "%", makeScalarLoad(loc, remaining, Type::intType()),
            cloneMirExpr(*trips[axis]));
        numerator = makeBinaryExpr(
            loc, "-", std::move(numerator),
            makeBinaryExpr(
                loc, "*", cloneMirExpr(*ordinal),
                makeIntConst(loc, update.wavefrontSchedule.weights[reversed])));
        taskLoop->body->statements.push_back(makeScalarStore(
            loc, privateInductions[axis], Type::intType(),
            makeBinaryExpr(loc, "+", std::move(ordinal),
                           makeIntConst(loc, update.nest.lowers[axis]))));
        taskLoop->body->statements.push_back(makeScalarStore(
            loc, remaining, Type::intType(),
            makeBinaryExpr(
                loc, "/", makeScalarLoad(loc, remaining, Type::intType()),
                cloneMirExpr(*trips[axis]))));
    }
    const std::int64_t derivedWeight =
        update.wavefrontSchedule.weights.back();
    MirExprPtr derivedOrdinal =
        derivedWeight == 1
            ? cloneMirExpr(*numerator)
            : makeBinaryExpr(loc, "/", cloneMirExpr(*numerator),
                             makeIntConst(loc, derivedWeight));
    taskLoop->body->statements.push_back(makeScalarStore(
        loc, privateInductions[derivedAxis], Type::intType(),
        makeBinaryExpr(loc, "+", std::move(derivedOrdinal),
                       makeIntConst(loc, update.nest.lowers[derivedAxis]))));

    MirExprPtr coordinateGuard = makeBinaryExpr(
        loc, ">=", cloneMirExpr(*numerator), makeIntConst(loc, 0));
    if (derivedWeight != 1) {
        coordinateGuard = makeBinaryExpr(
            loc, "&&", std::move(coordinateGuard),
            makeBinaryExpr(
                loc, "==",
                makeBinaryExpr(loc, "%", cloneMirExpr(*numerator),
                               makeIntConst(loc, derivedWeight)),
                makeIntConst(loc, 0)));
    }
    coordinateGuard = makeBinaryExpr(
        loc, "&&", std::move(coordinateGuard),
        makeBinaryExpr(
            loc, "<",
            makeScalarLoad(loc, privateInductions[derivedAxis],
                           Type::intType()),
            cloneMirExpr(*update.nest.uppers[derivedAxis])));
    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = loc;
    guard->condition = std::move(coordinateGuard);
    guard->thenStmt = std::move(pointNest);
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
    for (std::size_t dimension = 0; dimension < rank; ++dimension) {
        transformed->statements.push_back(makeScalarStore(
            loc, update.nest.inductions[dimension], Type::intType(),
            cloneMirExpr(*update.nest.uppers[dimension])));
    }

    MirExprPtr nonempty;
    for (const MirExprPtr& trip : trips) {
        MirExprPtr positive = makeBinaryExpr(
            loc, ">", cloneMirExpr(*trip), makeIntConst(loc, 0));
        nonempty = nonempty ? makeBinaryExpr(loc, "&&", std::move(nonempty),
                                             std::move(positive))
                            : std::move(positive);
    }
    auto version = std::make_unique<MirStmt>();
    version->kind = MirStmtKind::If;
    version->loc = loc;
    version->condition = std::move(nonempty);
    version->thenStmt = std::move(transformed);
    version->elseStmt = cloneMirStmt(*update.nest.loops.front());
    version->metadata["wavefront_sweep"] = "schedule-driven-version";
    return version;
}

MirStmtPtr makeWavefrontSweep(MirFunction& function,
                              const UpdateProof& update,
                              const std::set<std::string>& reserved) {
    if (supportsContractedRowMaterialization(update.wavefrontSchedule)) {
        return makeContractedRowWavefrontSweep(function, update, reserved);
    }
    return makeGeneralWavefrontSweep(function, update, reserved);
}

bool transformUpdate(MirFunction& function, const FillProof& fill,
                     UpdateProof& update,
                     const std::set<std::string>& reserved) {
    std::set<std::string> used;
    seedUsedNames(function, reserved, used);
    std::string carry;
    std::string next;
    const bool wavefrontOwnsInnermostAxis =
        update.nest.loops.size() == 2 &&
        update.nest.loops.front()->metadata["wavefront_requested"] == "true";
    if (update.hasInnermostUnitCarryRead && !wavefrontOwnsInnermostAxis) {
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
        writeWavefrontScheduleMetadata(*update.nest.loops.front(), update);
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

bool transformFunction(MirFunction& function, bool enableWavefront,
                       const std::set<std::string>& reserved) {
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
                writeWavefrontScheduleMetadata(*update.nest.loops.front(), update);
                if (supportsContractedRowMaterialization(
                        update.wavefrontSchedule)) {
                    update.nest.loops.front()->metadata["wavefront_requested"] =
                        "true";
                    update.nest.loops.front()->metadata["wavefront_ring_planes"] =
                        std::to_string(update.wavefrontRingPlanes);
                } else {
                    rewriteFutureLoads(update.store->expr, fill, update.nest,
                                       "");
                    MirStmtPtr wavefront =
                        makeGeneralWavefrontSweep(function, update, reserved);
                    if (!wavefront) continue;
                    block.statements[updateIndex] = std::move(wavefront);
                    function.metadata["wavefront_sweep"] =
                        "schedule-driven-full-storage";
                }
                function.metadata["wavefront_candidate"] =
                    "affine-dependence-schedule";
                changed = true;
            } else {
                changed |= transformUpdate(function, fill, update, reserved);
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

bool transformContractedFunction(MirFunction& function,
                                 const std::set<std::string>& reserved) {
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
            !readWavefrontScheduleMetadata(*statement,
                                           update.wavefrontSchedule) ||
            !supportsContractedRowMaterialization(
                update.wavefrontSchedule)) {
            continue;
        }
        update.wavefrontSafe = true;
        update.wavefrontTileSize = update.wavefrontSchedule.tileSize;
        update.maximumWavefrontDistance =
            update.wavefrontSchedule.maximumFrontierDistance;
        MirStmtPtr wavefront = makeWavefrontSweep(function, update, reserved);
        if (!wavefront) continue;
        statement = std::move(wavefront);
        function.metadata["wavefront_sweep"] =
            "affine-scheduled-ring";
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
        std::set<std::string> reserved;
        for (const MirDecl& global : module.globals) reserved.insert(global.name);
        for (const MirFunction& function : module.functions) {
            reserved.insert(function.name);
        }
        for (MirFunction& function : module.functions) {
            changed |= transformContractedFunction(function, reserved);
            changed |= transformFunction(function, true, reserved);
        }
        return changed;
    }
};

class LexicographicSweepForwardPass final : public MirPass {
public:
    std::string name() const override { return "lexicographic-sweep-forward"; }

    bool run(MirModule& module) override {
        bool changed = false;
        std::set<std::string> reserved;
        for (const MirDecl& global : module.globals) reserved.insert(global.name);
        for (const MirFunction& function : module.functions) {
            reserved.insert(function.name);
        }
        for (MirFunction& function : module.functions) {
            changed |= transformFunction(function, false, reserved);
        }
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(LexicographicWavefrontPass)
MC_DEFINE_MIR_PASS_FACTORY(LexicographicSweepForwardPass)

}  // namespace mc::mir_detail

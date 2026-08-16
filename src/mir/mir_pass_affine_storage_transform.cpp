#include "mir_pass_affine_storage.h"

namespace mc::mir_detail::affine_storage {

std::string freshGlobalName(const MirModule& module, const std::string& stem) {
    std::set<std::string> names;
    for (const MirDecl& global : module.globals) names.insert(global.name);
    for (const MirFunction& function : module.functions) {
        names.insert(function.name);
    }
    if (!names.count(stem)) return stem;
    for (std::size_t suffix = 1;; ++suffix) {
        std::string candidate = stem + "_" + std::to_string(suffix);
        if (!names.count(candidate)) return candidate;
    }
}

MirExprPtr ringIndex(MirExprPtr original, std::size_t ringPlanes) {
    if (ringPlanes == 1) return makeIntConst(original->loc, 0);
    const SourceLocation loc = original->loc;
    return makeBinaryExpr(loc, "&", std::move(original),
                          makeIntConst(loc, ringPlanes - 1));
}

void rewriteObjectExpr(MirExprPtr& expression, const std::string& object,
                       const std::string& ring, std::size_t ringPlanes) {
    if (!expression) return;
    if (expression->address && expression->address->name == object) {
        expression->address->name = ring;
        expression->address->indices.front() = ringIndex(
            std::move(expression->address->indices.front()), ringPlanes);
    }
    if (expression->address) {
        for (MirExprPtr& index : expression->address->indices) {
            rewriteObjectExpr(index, object, ring, ringPlanes);
        }
    }
    for (MirExprPtr& operand : expression->operands) {
        rewriteObjectExpr(operand, object, ring, ringPlanes);
    }
}

void rewriteObjectStmt(MirStmt& statement, const std::string& object,
                       const std::string& ring, std::size_t ringPlanes) {
    auto rewriteInit = [&](MirInit* init, auto&& self) -> void {
        if (!init) return;
        rewriteObjectExpr(init->expr, object, ring, ringPlanes);
        for (MirInitPtr& child : init->children) self(child.get(), self);
    };
    auto rewriteAddress = [&](std::unique_ptr<MirAddress>& address) {
        if (!address) return;
        if (address->name == object) {
            address->name = ring;
            address->indices.front() =
                ringIndex(std::move(address->indices.front()), ringPlanes);
        }
        for (MirExprPtr& index : address->indices) {
            rewriteObjectExpr(index, object, ring, ringPlanes);
        }
    };
    rewriteAddress(statement.address);
    rewriteAddress(statement.sourceAddress);
    rewriteAddress(statement.coefficientAddress);
    rewriteObjectExpr(statement.expr, object, ring, ringPlanes);
    rewriteObjectExpr(statement.secondaryExpr, object, ring, ringPlanes);
    rewriteObjectExpr(statement.condition, object, ring, ringPlanes);
    rewriteInit(statement.local.init.get(), rewriteInit);
    for (MirExprPtr& operand : statement.operands) {
        rewriteObjectExpr(operand, object, ring, ringPlanes);
    }
    if (statement.thenStmt) {
        rewriteObjectStmt(*statement.thenStmt, object, ring, ringPlanes);
    }
    if (statement.elseStmt) {
        rewriteObjectStmt(*statement.elseStmt, object, ring, ringPlanes);
    }
    if (statement.body) {
        rewriteObjectStmt(*statement.body, object, ring, ringPlanes);
    }
    for (MirStmtPtr& child : statement.statements) {
        rewriteObjectStmt(*child, object, ring, ringPlanes);
    }
}

MirStmtPtr makeSnapshotInitialization(const ContractionProof& proof,
                                      const std::string& snapshot,
                                      const std::string& induction) {
    const SourceLocation loc = proof.update->loc;
    MirStmtPtr result = makeBlock(loc);
    result->statements.push_back(makeInitializedScalarLocal(
        loc, induction, Type::intType(), makeIntConst(loc, 0)));
    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, induction, Type::intType()),
        cloneMirExpr(*proof.fillNest.axes.back().upper));
    loop->body = makeBlock(loc);
    std::vector<MirExprPtr> destination;
    destination.push_back(makeScalarLoad(loc, induction, Type::intType()));
    loop->body->statements.push_back(makeArrayStore(
        loc, snapshot, std::move(destination),
        cloneMirExpr(*proof.initialValue)));
    loop->body->statements.push_back(makeScalarStore(
        loc, induction, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, induction, Type::intType()),
                       makeIntConst(loc, 1))));
    result->statements.push_back(std::move(loop));
    return result;
}

MirStmtPtr makeSnapshotCopy(const ContractionProof& proof,
                            const SliceDemand& demand,
                            const std::string& ring,
                            const std::string& induction) {
    const SourceLocation loc = proof.update->loc;
    MirStmtPtr body = makeBlock(loc);
    body->statements.push_back(makeInitializedScalarLocal(
        loc, induction, Type::intType(), makeIntConst(loc, 0)));

    auto loop = std::make_unique<MirStmt>();
    loop->kind = MirStmtKind::While;
    loop->loc = loc;
    loop->condition = makeBinaryExpr(
        loc, "<", makeScalarLoad(loc, induction, Type::intType()),
        cloneMirExpr(*proof.fillNest.axes.back().upper));
    loop->body = makeBlock(loc);

    std::vector<MirExprPtr> source;
    source.push_back(ringIndex(
        makeScalarLoad(loc, proof.updateNest.axes.front().induction,
                       Type::intType()),
        proof.ringPlanes));
    for (std::size_t dimension = 1; dimension + 1 < demand.prefix.size() + 1;
         ++dimension) {
        source.push_back(cloneMirExpr(*demand.prefix[dimension]));
    }
    source.push_back(makeScalarLoad(loc, induction, Type::intType()));
    std::vector<MirExprPtr> destination;
    destination.push_back(makeScalarLoad(loc, induction, Type::intType()));
    loop->body->statements.push_back(makeArrayStore(
        loc, demand.snapshot, std::move(destination),
        makeArrayLoad(loc, ring, std::move(source))));
    loop->body->statements.push_back(makeScalarStore(
        loc, induction, Type::intType(),
        makeBinaryExpr(loc, "+",
                       makeScalarLoad(loc, induction, Type::intType()),
                       makeIntConst(loc, 1))));
    body->statements.push_back(std::move(loop));

    auto guard = std::make_unique<MirStmt>();
    guard->kind = MirStmtKind::If;
    guard->loc = loc;
    guard->condition = makeBinaryExpr(
        loc, "==",
        makeScalarLoad(loc, proof.updateNest.axes.front().induction,
                       Type::intType()),
        cloneMirExpr(*demand.prefix.front()));
    guard->thenStmt = std::move(body);
    guard->metadata["affine_array_contraction"] = "snapshot-copy";
    return guard;
}

bool materialize(MirModule& module, ContractionProof& proof,
                 std::vector<SliceDemand>& demands) {
    const std::string ring =
        freshGlobalName(module, "__mc_affine_ring_" + proof.object);
    MirDecl ringDecl;
    ringDecl.loc = proof.update->loc;
    ringDecl.name = ring;
    ringDecl.type = proof.objectType;
    ringDecl.type.dims.front() =
        static_cast<std::int64_t>(proof.ringPlanes);
    ringDecl.metadata["affine_array_contraction"] = "ring-buffer";
    ringDecl.metadata["ring_planes"] = std::to_string(proof.ringPlanes);
    module.globals.push_back(std::move(ringDecl));

    struct SnapshotKey {
        std::vector<MirExprPtr> prefix;
        std::string name;
    };
    std::vector<SnapshotKey> snapshots;
    for (SliceDemand& demand : demands) {
        auto existing = std::find_if(
            snapshots.begin(), snapshots.end(), [&](const SnapshotKey& item) {
                if (item.prefix.size() != demand.prefix.size()) return false;
                for (std::size_t index = 0; index < item.prefix.size(); ++index) {
                    if (!sameVectorExpr(*item.prefix[index],
                                        *demand.prefix[index])) {
                        return false;
                    }
                }
                return true;
            });
        if (existing != snapshots.end()) {
            demand.snapshot = existing->name;
            continue;
        }
        demand.snapshot = freshGlobalName(
            module, "__mc_affine_slice_" + proof.object + "_" +
                        std::to_string(snapshots.size()));
        SnapshotKey key;
        key.name = demand.snapshot;
        for (const MirExprPtr& index : demand.prefix) {
            key.prefix.push_back(cloneMirExpr(*index));
        }
        snapshots.push_back(std::move(key));
        MirDecl snapshot;
        snapshot.loc = proof.update->loc;
        snapshot.name = demand.snapshot;
        snapshot.type = Type::intType();
        snapshot.type.dims.push_back(proof.objectType.dims.back());
        snapshot.metadata["affine_array_contraction"] =
            "observable-snapshot";
        module.globals.push_back(std::move(snapshot));
    }

    rewriteObjectStmt(*proof.update, proof.object, ring, proof.ringPlanes);
    proof.fillStore->address->name = ring;
    proof.fillStore->address->indices.front() = ringIndex(
        std::move(proof.fillStore->address->indices.front()),
        proof.ringPlanes);

    LoopAxis& fillOuter = proof.fillNest.axes.front();
    MirExprPtr originalFillUpper = cloneMirExpr(*fillOuter.upper);
    fillOuter.loop->condition->operands[1] =
        makeIntConst(fillOuter.loop->loc,
                     static_cast<std::int64_t>(proof.ringPlanes));
    fillOuter.loop->metadata.erase("canonical");
    fillOuter.loop->metadata.erase("upper");
    fillOuter.loop->metadata["affine_array_contraction"] =
        "ring-initialization";
    proof.update->metadata["affine_array_contraction"] =
        "lexicographic-ring";
    proof.update->metadata["ring_planes"] =
        std::to_string(proof.ringPlanes);
    proof.update->metadata["affine_ring"] = ring;

    std::set<std::string> usedLocals;
    for (const MirDecl& global : module.globals) usedLocals.insert(global.name);
    for (const MirFunction& function : module.functions) {
        usedLocals.insert(function.name);
    }
    for (const ParameterInfo& parameter : proof.function->params) {
        usedLocals.insert(parameter.name);
    }
    collectFunctionLocalNames(*proof.function->body, usedLocals);
    std::size_t suffix = 0;
    auto nextLocal = [&](const std::string& stem) {
        std::string candidate;
        do {
            candidate = stem + "_" + std::to_string(suffix++);
        } while (usedLocals.count(candidate));
        usedLocals.insert(candidate);
        return candidate;
    };

    auto& top = proof.function->body->statements;
    std::vector<MirStmtPtr> afterFill;
    afterFill.push_back(makeScalarStore(
        fillOuter.loop->loc, fillOuter.induction, Type::intType(),
        makeSelect(
            fillOuter.loop->loc,
            makeBinaryExpr(fillOuter.loop->loc, "<",
                           makeIntConst(fillOuter.loop->loc, fillOuter.lower),
                           cloneMirExpr(*originalFillUpper)),
            std::move(originalFillUpper),
            makeIntConst(fillOuter.loop->loc, fillOuter.lower))));
    for (const SnapshotKey& item : snapshots) {
        afterFill.push_back(makeSnapshotInitialization(
            proof, item.name, nextLocal("__mc_snapshot_init")));
    }
    top.insert(top.begin() + static_cast<std::ptrdiff_t>(proof.fillIndex + 1),
               std::make_move_iterator(afterFill.begin()),
               std::make_move_iterator(afterFill.end()));

    MirStmt& outerBody = *proof.updateNest.axes.front().loop->body;
    auto latch = std::find_if(
        outerBody.statements.begin(), outerBody.statements.end(),
        [&](const MirStmtPtr& statement) {
            return statement.get() == proof.updateNest.axes.front().latch;
        });
    if (latch == outerBody.statements.end()) return false;
    std::set<std::string> emittedSnapshots;
    std::vector<MirStmtPtr> copies;
    for (const SliceDemand& demand : demands) {
        if (emittedSnapshots.insert(demand.snapshot).second) {
            copies.push_back(makeSnapshotCopy(
                proof, demand, ring, nextLocal("__mc_snapshot_copy")));
        }
    }
    outerBody.statements.insert(latch,
                                std::make_move_iterator(copies.begin()),
                                std::make_move_iterator(copies.end()));

    for (SliceDemand& demand : demands) {
        demand.addressExpr->address->name = demand.snapshot;
        demand.addressExpr->address->indices.clear();
        demand.addressExpr->address->type = Type::intType();
        demand.addressExpr->address->type.dims = {
            proof.objectType.dims.back()};
        demand.addressExpr->type = demand.addressExpr->address->type;
        demand.addressExpr->metadata["affine_array_contraction"] =
            "snapshot-read";
    }

    module.globals.erase(
        std::remove_if(module.globals.begin(), module.globals.end(),
                       [&](const MirDecl& global) {
                           return global.name == proof.object;
                       }),
        module.globals.end());
    proof.function->metadata["affine_array_contraction"] =
        "bounded-distance-ring-with-observable-snapshots";
    return true;
}

bool interveningStatementsSafe(const MirStmt& block, std::size_t first,
                               std::size_t second,
                               const std::string& object,
                               const std::unordered_map<std::string, bool>&
                                   pureFunctions) {
    static const std::set<std::string> memoryNeutralRuntimeCalls = {
        "getint", "getch", "getfloat", "putint", "putch", "putfloat",
        "starttime", "stoptime", "_sysy_starttime", "_sysy_stoptime"};
    auto callsAreSafe = [&](const MirExpr* expression, auto&& self) -> bool {
        if (!expression) return true;
        if (expression->kind == MirExprKind::Call) {
            const auto pure = pureFunctions.find(expression->callee);
            if ((pure == pureFunctions.end() || !pure->second) &&
                memoryNeutralRuntimeCalls.count(expression->callee) == 0) {
                return false;
            }
        }
        if (expression->address) {
            for (const MirExprPtr& index : expression->address->indices) {
                if (!self(index.get(), self)) return false;
            }
        }
        for (const MirExprPtr& operand : expression->operands) {
            if (!self(operand.get(), self)) return false;
        }
        return true;
    };
    auto statementCallsAreSafe = [&](const MirStmt& statement,
                                     auto&& self) -> bool {
        auto initializerIsSafe = [&](const MirInit* initializer,
                                     auto&& visitInit) -> bool {
            if (!initializer) return true;
            if (!callsAreSafe(initializer->expr.get(), callsAreSafe)) {
                return false;
            }
            for (const MirInitPtr& child : initializer->children) {
                if (!visitInit(child.get(), visitInit)) return false;
            }
            return true;
        };
        if (!initializerIsSafe(statement.local.init.get(), initializerIsSafe) ||
            !callsAreSafe(statement.expr.get(), callsAreSafe) ||
            !callsAreSafe(statement.secondaryExpr.get(), callsAreSafe) ||
            !callsAreSafe(statement.condition.get(), callsAreSafe)) {
            return false;
        }
        auto addressIsSafe = [&](const std::unique_ptr<MirAddress>& address) {
            if (!address) return true;
            for (const MirExprPtr& index : address->indices) {
                if (!callsAreSafe(index.get(), callsAreSafe)) return false;
            }
            return true;
        };
        if (!addressIsSafe(statement.address) ||
            !addressIsSafe(statement.sourceAddress) ||
            !addressIsSafe(statement.coefficientAddress)) {
            return false;
        }
        for (const MirExprPtr& operand : statement.operands) {
            if (!callsAreSafe(operand.get(), callsAreSafe)) return false;
        }
        if (statement.thenStmt && !self(*statement.thenStmt, self)) return false;
        if (statement.elseStmt && !self(*statement.elseStmt, self)) return false;
        if (statement.body && !self(*statement.body, self)) return false;
        for (const MirStmtPtr& child : statement.statements) {
            if (!self(*child, self)) return false;
        }
        return true;
    };
    for (std::size_t index = first + 1; index < second; ++index) {
        if (containsObjectStmt(*block.statements[index], object) ||
            !statementCallsAreSafe(*block.statements[index],
                                   statementCallsAreSafe)) {
            return false;
        }
    }
    return true;
}

bool objectIsShadowedAtFill(const MirFunction& function, const MirStmt& block,
                            std::size_t fillIndex,
                            const std::string& object) {
    for (const ParameterInfo& parameter : function.params) {
        if (parameter.name == object) return true;
    }
    for (std::size_t index = 0; index < fillIndex; ++index) {
        const MirStmt& statement = *block.statements[index];
        if (statement.kind == MirStmtKind::Local &&
            statement.local.name == object) {
            return true;
        }
    }
    std::set<std::string> nestedDeclarations;
    collectDeclaredNames(*block.statements[fillIndex], nestedDeclarations);
    return nestedDeclarations.count(object) != 0;
}

bool transformOne(MirModule& module) {
    const auto pureFunctions = analyzePureScalarFunctions(module);
    for (MirFunction& function : module.functions) {
        if (!function.body || function.body->kind != MirStmtKind::Block) continue;
        MirStmt& top = *function.body;
        for (std::size_t fillIndex = 0; fillIndex < top.statements.size();
             ++fillIndex) {
            ContractionProof proof;
            if (!proveConstantFill(*top.statements[fillIndex], proof,
                                   pureFunctions) ||
                objectIsShadowedAtFill(function, top, fillIndex,
                                       proof.object)) {
                continue;
            }
            auto global = std::find_if(
                module.globals.begin(), module.globals.end(),
                [&](const MirDecl& declaration) {
                    return declaration.name == proof.object &&
                           !declaration.isConst &&
                           declaration.type.scalar == ScalarKind::Int &&
                           declaration.type.dims.size() ==
                               proof.fillNest.axes.size() &&
                           std::all_of(
                               declaration.type.dims.begin(),
                               declaration.type.dims.end(),
                               [](std::int64_t extent) { return extent > 0; });
                });
            if (global == module.globals.end()) continue;
            proof.function = &function;
            proof.objectType = global->type;
            proof.fillIndex = fillIndex;

            for (std::size_t updateIndex = fillIndex + 1;
                 updateIndex < top.statements.size(); ++updateIndex) {
                if (!interveningStatementsSafe(top, fillIndex, updateIndex,
                                               proof.object, pureFunctions)) {
                    break;
                }
                proof.updateNest.axes.clear();
                if (!proveUpdate(*top.statements[updateIndex], proof)) continue;
                proof.updateIndex = updateIndex;
                std::vector<SliceDemand> demands;
                if (!collectDemands(module, proof, demands)) continue;
                return materialize(module, proof, demands);
            }
        }
    }
    return false;
}

}  // namespace mc::mir_detail::affine_storage

namespace mc::mir_detail {

class AffineArrayContractionPass final : public MirPass {
public:
    std::string name() const override { return "affine-array-contraction"; }

    bool run(MirModule& module) override {
        bool changed = false;
        while (affine_storage::transformOne(module)) changed = true;
        return changed;
    }
};

MC_DEFINE_MIR_PASS_FACTORY(AffineArrayContractionPass)

}  // namespace mc::mir_detail

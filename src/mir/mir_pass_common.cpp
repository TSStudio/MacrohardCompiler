#include "mir_pass_support.h"

namespace mc::mir_detail {

bool isScalarConst(const MirExpr& expr) {
    return expr.kind == MirExprKind::Const && expr.type.isNumeric();
}

bool isFloatType(const Type& type) {
    return type.scalar == ScalarKind::Float && type.isScalar();
}

std::int64_t parseInt(const std::string& text) {
    errno = 0;
    char* end = nullptr;
    long long value = std::strtoll(text.c_str(), &end, 0);
    if (errno != 0 || end == text.c_str()) {
        return 0;
    }
    return static_cast<std::int64_t>(value);
}

double parseFloat(const std::string& text) {
    errno = 0;
    char* end = nullptr;
    double value = std::strtod(text.c_str(), &end);
    if (errno != 0 || end == text.c_str()) {
        return 0.0;
    }
    return value;
}

double numericValue(const MirExpr& expr) {
    if (isFloatType(expr.type)) {
        return static_cast<double>(static_cast<float>(parseFloat(expr.value)));
    }
    return static_cast<double>(intValue(expr));
}

std::int64_t intValue(const MirExpr& expr) {
    if (isFloatType(expr.type)) {
        return static_cast<std::int64_t>(static_cast<float>(parseFloat(expr.value)));
    }
    const std::int64_t value = parseInt(expr.value);
    if (expr.type.scalar != ScalarKind::Int) return value;
    const std::uint32_t bits = static_cast<std::uint32_t>(value);
    if (bits <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        return bits;
    }
    return static_cast<std::int64_t>(bits) - (std::int64_t{1} << 32);
}

std::string formatFloat(double value) {
    std::ostringstream out;
    out.precision(17);
    out << value;
    return out.str();
}

MirExprPtr makeConst(SourceLocation loc, Type type, const std::string& value) {
    auto expr = std::make_unique<MirExpr>();
    expr->kind = MirExprKind::Const;
    expr->loc = loc;
    expr->type = std::move(type);
    expr->value = value;
    return expr;
}

MirExprPtr makeIntConst(SourceLocation loc, std::int64_t value) {
    return makeConst(loc, Type::intType(), std::to_string(value));
}

MirExprPtr makeInt64Const(SourceLocation loc, std::int64_t value) {
    return makeConst(loc, Type::int64Type(), std::to_string(value));
}

MirExprPtr makeCastExpr(SourceLocation loc, const std::string& op, Type type,
                        MirExprPtr operand) {
    auto expr = std::make_unique<MirExpr>();
    expr->kind = MirExprKind::Cast;
    expr->loc = loc;
    expr->type = std::move(type);
    expr->op = op;
    expr->operands.push_back(std::move(operand));
    return expr;
}

MirExprPtr makeTypedConst(SourceLocation loc, const Type& type, double value) {
    if (isFloatType(type)) {
        return makeConst(loc, type, formatFloat(value));
    }
    return makeConst(loc, type, std::to_string(static_cast<std::int64_t>(value)));
}

bool isZero(const MirExpr& expr) {
    return isScalarConst(expr) && numericValue(expr) == 0.0;
}

bool isOne(const MirExpr& expr) {
    return isScalarConst(expr) && numericValue(expr) == 1.0;
}

bool constBool(const MirExpr& expr, bool& out) {
    if (!isScalarConst(expr)) {
        return false;
    }
    out = numericValue(expr) != 0.0;
    return true;
}

bool exprHasSideEffects(const MirExpr& expr);

bool addressHasSideEffects(const MirAddress& address) {
    for (const auto& index : address.indices) {
        if (exprHasSideEffects(*index)) {
            return true;
        }
    }
    return false;
}

bool exprHasSideEffects(const MirExpr& expr) {
    if (expr.kind == MirExprKind::Call) {
        return true;
    }
    if (expr.address && addressHasSideEffects(*expr.address)) {
        return true;
    }
    for (const auto& operand : expr.operands) {
        if (exprHasSideEffects(*operand)) {
            return true;
        }
    }
    return false;
}

bool initHasSideEffects(const MirInit& init) {
    if (init.expr && exprHasSideEffects(*init.expr)) {
        return true;
    }
    for (const auto& child : init.children) {
        if (initHasSideEffects(*child)) {
            return true;
        }
    }
    return false;
}

bool stmtTerminates(const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::Return || stmt.kind == MirStmtKind::Break ||
        stmt.kind == MirStmtKind::Continue) {
        return true;
    }
    if (stmt.kind == MirStmtKind::Block) {
        return !stmt.statements.empty() && stmtTerminates(*stmt.statements.back());
    }
    if (stmt.kind == MirStmtKind::If) {
        return stmt.thenStmt && stmt.elseStmt && stmtTerminates(*stmt.thenStmt) &&
               stmtTerminates(*stmt.elseStmt);
    }
    return false;
}

void collectAddressReads(const MirAddress& address, std::set<std::string>& reads);
void collectExprReads(const MirExpr& expr, std::set<std::string>& reads);

void collectAddressReads(const MirAddress& address, std::set<std::string>& reads) {
    reads.insert(address.name);
    for (const auto& index : address.indices) {
        collectExprReads(*index, reads);
    }
}

void collectExprReads(const MirExpr& expr, std::set<std::string>& reads) {
    if (expr.address) {
        collectAddressReads(*expr.address, reads);
    }
    for (const auto& operand : expr.operands) {
        collectExprReads(*operand, reads);
    }
}

void collectInitReads(const MirInit& init, std::set<std::string>& reads) {
    if (init.expr) {
        collectExprReads(*init.expr, reads);
    }
    for (const auto& child : init.children) {
        collectInitReads(*child, reads);
    }
}

void collectStmtReadsWrites(const MirStmt& stmt, std::set<std::string>& reads,
                            std::set<std::string>& writes) {
    switch (stmt.kind) {
        case MirStmtKind::Local:
            writes.insert(stmt.local.name);
            if (stmt.local.init) {
                collectInitReads(*stmt.local.init, reads);
            }
            break;
        case MirStmtKind::Store:
            if (stmt.address) {
                writes.insert(stmt.address->name);
                for (const auto& index : stmt.address->indices) {
                    collectExprReads(*index, reads);
                }
            }
            if (stmt.expr) {
                collectExprReads(*stmt.expr, reads);
            }
            break;
        case MirStmtKind::VectorMulAdd:
            if (stmt.address) {
                auto mode = stmt.metadata.find("mode");
                if (mode == stmt.metadata.end() ||
                    mode->second != "conditional-dot-i32") {
                    writes.insert(stmt.address->name);
                }
                collectAddressReads(*stmt.address, reads);
            }
            if (stmt.sourceAddress) collectAddressReads(*stmt.sourceAddress, reads);
            if (stmt.coefficientAddress) collectAddressReads(*stmt.coefficientAddress, reads);
            if (stmt.expr) collectExprReads(*stmt.expr, reads);
            if (stmt.condition) collectExprReads(*stmt.condition, reads);
            break;
        case MirStmtKind::VectorFill:
            if (stmt.address) {
                writes.insert(stmt.address->name);
                collectAddressReads(*stmt.address, reads);
            }
            if (stmt.sourceAddress) {
                writes.insert(stmt.sourceAddress->name);
                collectAddressReads(*stmt.sourceAddress, reads);
            }
            if (stmt.expr) collectExprReads(*stmt.expr, reads);
            break;
        case MirStmtKind::VectorAxpy:
        case MirStmtKind::VectorDivAdd:
            if (stmt.address) {
                writes.insert(stmt.address->name);
                collectAddressReads(*stmt.address, reads);
            }
            if (stmt.sourceAddress) collectAddressReads(*stmt.sourceAddress, reads);
            if (stmt.coefficientAddress) collectAddressReads(*stmt.coefficientAddress, reads);
            if (stmt.expr) collectExprReads(*stmt.expr, reads);
            if (stmt.condition) collectExprReads(*stmt.condition, reads);
            if (stmt.secondaryExpr) collectExprReads(*stmt.secondaryExpr, reads);
            break;
        case MirStmtKind::ParallelFor:
            if (stmt.address) writes.insert(stmt.address->name);
            if (stmt.expr) collectExprReads(*stmt.expr, reads);
            if (stmt.secondaryExpr) collectExprReads(*stmt.secondaryExpr, reads);
            if (stmt.condition) collectExprReads(*stmt.condition, reads);
            for (const MirExprPtr& operand : stmt.operands) collectExprReads(*operand, reads);
            break;
        case MirStmtKind::Eval:
        case MirStmtKind::Return:
            if (stmt.expr) {
                collectExprReads(*stmt.expr, reads);
            }
            break;
        case MirStmtKind::If:
            if (stmt.condition) {
                collectExprReads(*stmt.condition, reads);
            }
            if (stmt.thenStmt) {
                collectStmtReadsWrites(*stmt.thenStmt, reads, writes);
            }
            if (stmt.elseStmt) {
                collectStmtReadsWrites(*stmt.elseStmt, reads, writes);
            }
            break;
        case MirStmtKind::While:
            if (stmt.condition) {
                collectExprReads(*stmt.condition, reads);
            }
            if (stmt.body) {
                collectStmtReadsWrites(*stmt.body, reads, writes);
            }
            break;
        case MirStmtKind::Block:
            for (const auto& child : stmt.statements) {
                collectStmtReadsWrites(*child, reads, writes);
            }
            break;
        case MirStmtKind::Nop:
        case MirStmtKind::Break:
        case MirStmtKind::Continue:
            break;
    }

    // Pseudo statements gained additional expression and address fields over time.
    // Treat every non-destination field as a read even when a kind-specific case
    // above already visited it; sets make duplicate visits harmless.
    if (stmt.sourceAddress) collectAddressReads(*stmt.sourceAddress, reads);
    if (stmt.coefficientAddress) collectAddressReads(*stmt.coefficientAddress, reads);
    if (stmt.secondaryExpr) collectExprReads(*stmt.secondaryExpr, reads);
    for (const MirExprPtr& operand : stmt.operands) {
        if (operand) collectExprReads(*operand, reads);
    }
}

void collectTransparentStatements(MirStmt& stmt,
                                  std::vector<MirStmt*>& statements) {
    if (stmt.kind == MirStmtKind::Nop) return;
    if (stmt.kind == MirStmtKind::Block) {
        for (MirStmtPtr& child : stmt.statements) {
            if (child) collectTransparentStatements(*child, statements);
        }
        return;
    }
    statements.push_back(&stmt);
}

void collectTransparentStatements(
    const MirStmt& stmt, std::vector<const MirStmt*>& statements) {
    if (stmt.kind == MirStmtKind::Nop) return;
    if (stmt.kind == MirStmtKind::Block) {
        for (const MirStmtPtr& child : stmt.statements) {
            if (child) collectTransparentStatements(*child, statements);
        }
        return;
    }
    statements.push_back(&stmt);
}

bool stmtHasCall(const MirStmt& stmt);

bool exprHasCall(const MirExpr& expr) {
    if (expr.kind == MirExprKind::Call) {
        return true;
    }
    if (expr.address) {
        for (const auto& index : expr.address->indices) {
            if (exprHasCall(*index)) {
                return true;
            }
        }
    }
    for (const auto& operand : expr.operands) {
        if (exprHasCall(*operand)) {
            return true;
        }
    }
    return false;
}

bool initHasCall(const MirInit& init) {
    if (init.expr && exprHasCall(*init.expr)) {
        return true;
    }
    for (const auto& child : init.children) {
        if (initHasCall(*child)) {
            return true;
        }
    }
    return false;
}

bool stmtHasCall(const MirStmt& stmt) {
    if (stmt.local.init && initHasCall(*stmt.local.init)) {
        return true;
    }
    if (stmt.expr && exprHasCall(*stmt.expr)) {
        return true;
    }
    if (stmt.condition && exprHasCall(*stmt.condition)) {
        return true;
    }
    if (stmt.secondaryExpr && exprHasCall(*stmt.secondaryExpr)) return true;
    for (const MirExprPtr& operand : stmt.operands) {
        if (operand && exprHasCall(*operand)) return true;
    }
    auto addressHasCall = [&](const std::unique_ptr<MirAddress>& address) {
        if (!address) return false;
        for (const auto& index : address->indices) {
            if (exprHasCall(*index)) {
                return true;
            }
        }
        return false;
    };
    if (addressHasCall(stmt.address) || addressHasCall(stmt.sourceAddress) ||
        addressHasCall(stmt.coefficientAddress))
        return true;
    if (stmt.thenStmt && stmtHasCall(*stmt.thenStmt)) {
        return true;
    }
    if (stmt.elseStmt && stmtHasCall(*stmt.elseStmt)) {
        return true;
    }
    if (stmt.body && stmtHasCall(*stmt.body)) {
        return true;
    }
    for (const auto& child : stmt.statements) {
        if (stmtHasCall(*child)) {
            return true;
        }
    }
    return false;
}

bool stmtHasBreakOrContinue(const MirStmt& stmt) {
    if (stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue) {
        return true;
    }
    if (stmt.thenStmt && stmtHasBreakOrContinue(*stmt.thenStmt)) {
        return true;
    }
    if (stmt.elseStmt && stmtHasBreakOrContinue(*stmt.elseStmt)) {
        return true;
    }
    if (stmt.body && stmtHasBreakOrContinue(*stmt.body)) {
        return true;
    }
    for (const auto& child : stmt.statements) {
        if (stmtHasBreakOrContinue(*child)) {
            return true;
        }
    }
    return false;
}

bool stmtHasEscapingLoopControl(const MirStmt& stmt, int nestedLoops) {
    if (stmt.kind == MirStmtKind::Return) return true;
    if (stmt.kind == MirStmtKind::Break || stmt.kind == MirStmtKind::Continue) {
        return nestedLoops == 0;
    }
    if (stmt.thenStmt && stmtHasEscapingLoopControl(*stmt.thenStmt, nestedLoops)) return true;
    if (stmt.elseStmt && stmtHasEscapingLoopControl(*stmt.elseStmt, nestedLoops)) return true;
    if (stmt.body) {
        int bodyDepth = nestedLoops + (stmt.kind == MirStmtKind::While ? 1 : 0);
        if (stmtHasEscapingLoopControl(*stmt.body, bodyDepth)) return true;
    }
    for (const MirStmtPtr& child : stmt.statements) {
        if (stmtHasEscapingLoopControl(*child, nestedLoops)) return true;
    }
    return false;
}

bool stmtStoresScalarName(const MirStmt& stmt, const std::string& name) {
    if (stmt.kind == MirStmtKind::Store && stmt.address && stmt.address->indices.empty() &&
        stmt.address->name == name) {
        return true;
    }
    if (stmt.thenStmt && stmtStoresScalarName(*stmt.thenStmt, name)) return true;
    if (stmt.elseStmt && stmtStoresScalarName(*stmt.elseStmt, name)) return true;
    if (stmt.body && stmtStoresScalarName(*stmt.body, name)) return true;
    for (const auto& child : stmt.statements) {
        if (child && stmtStoresScalarName(*child, name)) return true;
    }
    return false;
}

std::string exprSummary(const MirExpr& expr) {
    if (expr.kind == MirExprKind::Const || expr.kind == MirExprKind::String) {
        return expr.value;
    }
    if ((expr.kind == MirExprKind::Load || expr.kind == MirExprKind::Address) && expr.address) {
        return expr.address->name;
    }
    if (expr.kind == MirExprKind::Unary && !expr.operands.empty()) {
        return expr.op + exprSummary(*expr.operands.front());
    }
    if (expr.kind == MirExprKind::Binary && expr.operands.size() == 2) {
        return "(" + exprSummary(*expr.operands[0]) + expr.op + exprSummary(*expr.operands[1]) + ")";
    }
    if (expr.kind == MirExprKind::Call) {
        return expr.callee + "(...)";
    }
    return "?";
}

bool foldExpr(MirExprPtr& expr);
bool foldInit(MirInit& init);
bool foldStmt(MirStmt& stmt);

}  // namespace mc::mir_detail

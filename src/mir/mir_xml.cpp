#include "ir.h"

#include <ostream>

#include "pugixml.hpp"

namespace mc {

namespace {
void addLocation(pugi::xml_node node, SourceLocation loc) {
    node.append_attribute("line").set_value(loc.line);
    node.append_attribute("column").set_value(loc.column);
}

void addMetadata(pugi::xml_node node, const MirMetadata& metadata) {
    for (const auto& item : metadata) {
        if (!node.attribute(item.first.c_str())) {
            node.append_attribute(item.first.c_str()).set_value(item.second.c_str());
        }
    }
}

pugi::xml_node appendNode(pugi::xml_node parent, const char* name, SourceLocation loc,
                          const MirMetadata& metadata = {}) {
    pugi::xml_node node = parent.append_child(name);
    addLocation(node, loc);
    addMetadata(node, metadata);
    return node;
}
void appendExprXml(pugi::xml_node parent, const MirExpr& expr);

void appendAddressXml(pugi::xml_node parent, const MirAddress& address) {
    pugi::xml_node node = appendNode(parent, "Address", address.loc, address.metadata);
    node.append_attribute("name").set_value(address.name.c_str());
    node.append_attribute("type").set_value(address.type.str().c_str());
    for (const auto& index : address.indices) {
        pugi::xml_node indexNode = appendNode(node, "Index", index->loc);
        appendExprXml(indexNode, *index);
    }
}

void appendExprXml(pugi::xml_node parent, const MirExpr& expr) {
    if (expr.kind == MirExprKind::Const) {
        pugi::xml_node node = appendNode(parent, "Const", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        node.append_attribute("value").set_value(expr.value.c_str());
        return;
    }
    if (expr.kind == MirExprKind::String) {
        pugi::xml_node node = appendNode(parent, "String", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        node.append_attribute("value").set_value(expr.value.c_str());
        return;
    }
    if (expr.kind == MirExprKind::Address) {
        if (expr.address) {
            appendAddressXml(parent, *expr.address);
        }
        return;
    }
    if (expr.kind == MirExprKind::Load) {
        pugi::xml_node node = appendNode(parent, "Load", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        if (expr.address) {
            appendAddressXml(node, *expr.address);
        }
        return;
    }
    if (expr.kind == MirExprKind::Unary) {
        pugi::xml_node node = appendNode(parent, "Unary", expr.loc, expr.metadata);
        node.append_attribute("op").set_value(expr.op.c_str());
        node.append_attribute("type").set_value(expr.type.str().c_str());
        if (!expr.operands.empty()) {
            appendExprXml(node, *expr.operands.front());
        }
        return;
    }
    if (expr.kind == MirExprKind::Cast) {
        pugi::xml_node node = appendNode(parent, "Cast", expr.loc, expr.metadata);
        node.append_attribute("op").set_value(expr.op.c_str());
        node.append_attribute("type").set_value(expr.type.str().c_str());
        if (!expr.operands.empty()) appendExprXml(node, *expr.operands.front());
        return;
    }
    if (expr.kind == MirExprKind::Binary) {
        pugi::xml_node node = appendNode(parent, "Binary", expr.loc, expr.metadata);
        node.append_attribute("op").set_value(expr.op.c_str());
        node.append_attribute("type").set_value(expr.type.str().c_str());
        for (const auto& operand : expr.operands) {
            appendExprXml(node, *operand);
        }
        return;
    }
    if (expr.kind == MirExprKind::Select) {
        pugi::xml_node node = appendNode(parent, "Select", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        static const char* names[] = {"Condition", "Then", "Else"};
        for (std::size_t i = 0; i < expr.operands.size() && i < 3; ++i) {
            pugi::xml_node child = appendNode(node, names[i], expr.operands[i]->loc);
            appendExprXml(child, *expr.operands[i]);
        }
        return;
    }
    if (expr.kind == MirExprKind::VectorConstruct ||
        expr.kind == MirExprKind::VectorSplat ||
        expr.kind == MirExprKind::VectorExtract ||
        expr.kind == MirExprKind::VectorInsert ||
        expr.kind == MirExprKind::VectorDot) {
        const char* name = "VectorConstruct";
        if (expr.kind == MirExprKind::VectorSplat) name = "VectorSplat";
        if (expr.kind == MirExprKind::VectorExtract) name = "VectorExtract";
        if (expr.kind == MirExprKind::VectorInsert) name = "VectorInsert";
        if (expr.kind == MirExprKind::VectorDot) name = "VectorDot";
        pugi::xml_node node = appendNode(parent, name, expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        if (!expr.value.empty()) node.append_attribute("lane").set_value(expr.value.c_str());
        for (const auto& operand : expr.operands) appendExprXml(node, *operand);
        return;
    }
    if (expr.kind == MirExprKind::WideMulMod) {
        pugi::xml_node node = appendNode(parent, "WideMulMod", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        for (const auto& operand : expr.operands) appendExprXml(node, *operand);
        return;
    }
    if (expr.kind == MirExprKind::ArithmeticRecurrence) {
        pugi::xml_node node =
            appendNode(parent, "ArithmeticRecurrence", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        node.append_attribute("operation").set_value(expr.op.c_str());
        node.append_attribute("parameter").set_value(expr.value.c_str());
        for (const auto& operand : expr.operands) appendExprXml(node, *operand);
        return;
    }
    if (expr.kind == MirExprKind::VectorMapReduce) {
        pugi::xml_node node =
            appendNode(parent, "VectorMapReduce", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        node.append_attribute("operation").set_value(expr.op.c_str());
        node.append_attribute("modulus").set_value(expr.value.c_str());
        for (const auto& operand : expr.operands) appendExprXml(node, *operand);
        return;
    }
    if (expr.kind == MirExprKind::CountTrailingZeros) {
        pugi::xml_node node = appendNode(parent, "CountTrailingZeros", expr.loc, expr.metadata);
        node.append_attribute("type").set_value(expr.type.str().c_str());
        for (const auto& operand : expr.operands) appendExprXml(node, *operand);
        return;
    }
    if (expr.kind == MirExprKind::Call) {
        pugi::xml_node node = appendNode(parent, "Call", expr.loc, expr.metadata);
        node.append_attribute("callee").set_value(expr.callee.c_str());
        node.append_attribute("type").set_value(expr.type.str().c_str());
        for (const auto& arg : expr.operands) {
            pugi::xml_node argNode = appendNode(node, "Arg", arg->loc);
            argNode.append_attribute("type").set_value(arg->type.str().c_str());
            appendExprXml(argNode, *arg);
        }
    }
}

void appendInitXml(pugi::xml_node parent, const MirInit& init) {
    if (init.kind == MirInitKind::Expr) {
        pugi::xml_node node = appendNode(parent, "InitValue", init.loc, init.metadata);
        if (init.expr) {
            appendExprXml(node, *init.expr);
        }
        return;
    }
    pugi::xml_node list = appendNode(parent, "InitList", init.loc, init.metadata);
    for (const auto& child : init.children) {
        appendInitXml(list, *child);
    }
}

pugi::xml_node appendDeclXml(pugi::xml_node parent, const MirDecl& decl, const char* name) {
    pugi::xml_node node = appendNode(parent, name, decl.loc, decl.metadata);
    node.append_attribute("name").set_value(decl.name.c_str());
    node.append_attribute("type").set_value(decl.type.str().c_str());
    node.append_attribute("const").set_value(decl.isConst);
    if (decl.init) {
        appendInitXml(node, *decl.init);
    }
    return node;
}

void appendStmtXml(pugi::xml_node parent, const MirStmt& stmt);

void appendBlockXml(pugi::xml_node parent, const MirStmt& block) {
    pugi::xml_node node = appendNode(parent, "Block", block.loc, block.metadata);
    for (const auto& child : block.statements) {
        appendStmtXml(node, *child);
    }
}

void appendStmtXml(pugi::xml_node parent, const MirStmt& stmt) {
    switch (stmt.kind) {
        case MirStmtKind::Nop:
            appendNode(parent, "Nop", stmt.loc, stmt.metadata);
            return;
        case MirStmtKind::Local:
            addMetadata(appendDeclXml(parent, stmt.local, "Local"), stmt.metadata);
            return;
        case MirStmtKind::Store: {
            pugi::xml_node node = appendNode(parent, "Store", stmt.loc, stmt.metadata);
            if (stmt.address) {
                appendAddressXml(node, *stmt.address);
            }
            pugi::xml_node value = node.append_child("Value");
            if (stmt.expr) {
                appendExprXml(value, *stmt.expr);
            }
            return;
        }
        case MirStmtKind::Eval: {
            pugi::xml_node node = appendNode(parent, "Eval", stmt.loc, stmt.metadata);
            if (stmt.expr) {
                appendExprXml(node, *stmt.expr);
            }
            return;
        }
        case MirStmtKind::VectorMulAdd: {
            pugi::xml_node node = appendNode(parent, "VectorMulAdd", stmt.loc, stmt.metadata);
            if (stmt.address) appendAddressXml(node.append_child("Destination"), *stmt.address);
            if (stmt.sourceAddress) {
                appendAddressXml(node.append_child("Source"), *stmt.sourceAddress);
            }
            if (stmt.coefficientAddress) {
                appendAddressXml(node.append_child("Coefficient"), *stmt.coefficientAddress);
            }
            pugi::xml_node count = node.append_child("Count");
            if (stmt.expr) appendExprXml(count, *stmt.expr);
            if (stmt.secondaryExpr) {
                appendExprXml(node.append_child("ReductionCount"), *stmt.secondaryExpr);
            }
            if (!stmt.operands.empty()) {
                pugi::xml_node operands = node.append_child("Operands");
                for (const MirExprPtr& operand : stmt.operands) {
                    appendExprXml(operands, *operand);
                }
            }
            return;
        }
        case MirStmtKind::VectorFill: {
            pugi::xml_node node = appendNode(parent, "VectorFill", stmt.loc, stmt.metadata);
            if (stmt.address) appendAddressXml(node.append_child("Destination0"), *stmt.address);
            if (stmt.sourceAddress) {
                appendAddressXml(node.append_child("Destination1"), *stmt.sourceAddress);
            }
            pugi::xml_node value0 = node.append_child("Value0");
            if (stmt.condition) appendExprXml(value0, *stmt.condition);
            pugi::xml_node value1 = node.append_child("Value1");
            if (stmt.secondaryExpr) appendExprXml(value1, *stmt.secondaryExpr);
            pugi::xml_node count = node.append_child("Count");
            if (stmt.expr) appendExprXml(count, *stmt.expr);
            return;
        }
        case MirStmtKind::VectorAxpy: {
            pugi::xml_node node = appendNode(parent, "VectorAxpy", stmt.loc, stmt.metadata);
            if (stmt.address) appendAddressXml(node.append_child("Destination"), *stmt.address);
            if (stmt.sourceAddress) appendAddressXml(node.append_child("Source"), *stmt.sourceAddress);
            if (stmt.coefficientAddress) {
                appendAddressXml(node.append_child("Source2"), *stmt.coefficientAddress);
            }
            pugi::xml_node coefficient = node.append_child("Coefficient");
            if (stmt.condition) appendExprXml(coefficient, *stmt.condition);
            if (stmt.secondaryExpr) {
                pugi::xml_node coefficient2 = node.append_child("Coefficient2");
                appendExprXml(coefficient2, *stmt.secondaryExpr);
            }
            pugi::xml_node count = node.append_child("Count");
            if (stmt.expr) appendExprXml(count, *stmt.expr);
            return;
        }
        case MirStmtKind::VectorDivAdd: {
            pugi::xml_node node = appendNode(parent, "VectorDivAdd", stmt.loc, stmt.metadata);
            if (stmt.address) appendAddressXml(node.append_child("Destination"), *stmt.address);
            pugi::xml_node divisor = node.append_child("Divisor");
            if (stmt.condition) appendExprXml(divisor, *stmt.condition);
            pugi::xml_node addend = node.append_child("Addend");
            if (stmt.secondaryExpr) appendExprXml(addend, *stmt.secondaryExpr);
            pugi::xml_node count = node.append_child("Count");
            if (stmt.expr) appendExprXml(count, *stmt.expr);
            return;
        }
        case MirStmtKind::ParallelFor: {
            pugi::xml_node node = appendNode(parent, "ParallelFor", stmt.loc, stmt.metadata);
            pugi::xml_node lower = node.append_child("Lower");
            if (stmt.expr) appendExprXml(lower, *stmt.expr);
            pugi::xml_node upper = node.append_child("Upper");
            if (stmt.secondaryExpr) appendExprXml(upper, *stmt.secondaryExpr);
            pugi::xml_node captures = node.append_child("Captures");
            for (std::size_t index = 0; index < stmt.operands.size(); ++index) {
                pugi::xml_node capture = captures.append_child("Capture");
                if (index < stmt.captures.size()) {
                    capture.append_attribute("name").set_value(stmt.captures[index].name.c_str());
                    capture.append_attribute("type").set_value(stmt.captures[index].type.str().c_str());
                }
                appendExprXml(capture, *stmt.operands[index]);
            }
            return;
        }
        case MirStmtKind::If: {
            pugi::xml_node node = appendNode(parent, "If", stmt.loc, stmt.metadata);
            pugi::xml_node cond = node.append_child("Condition");
            if (stmt.condition) {
                appendExprXml(cond, *stmt.condition);
            }
            pugi::xml_node thenNode = node.append_child("Then");
            if (stmt.thenStmt) {
                appendStmtXml(thenNode, *stmt.thenStmt);
            }
            if (stmt.elseStmt) {
                pugi::xml_node elseNode = node.append_child("Else");
                appendStmtXml(elseNode, *stmt.elseStmt);
            }
            return;
        }
        case MirStmtKind::While: {
            const char* nodeName = "While";
            auto found = stmt.metadata.find("canonical");
            if (found != stmt.metadata.end() && found->second == "true") {
                nodeName = "CanonicalLoop";
            }
            pugi::xml_node node = appendNode(parent, nodeName, stmt.loc, stmt.metadata);
            if (!node.attribute("parallel_candidate")) {
                node.append_attribute("parallel_candidate").set_value("unknown");
            }
            pugi::xml_node cond = node.append_child("Condition");
            if (stmt.condition) {
                appendExprXml(cond, *stmt.condition);
            }
            pugi::xml_node body = node.append_child("Body");
            if (stmt.body) {
                appendStmtXml(body, *stmt.body);
            }
            return;
        }
        case MirStmtKind::Break:
            appendNode(parent, "Break", stmt.loc, stmt.metadata);
            return;
        case MirStmtKind::Continue:
            appendNode(parent, "Continue", stmt.loc, stmt.metadata);
            return;
        case MirStmtKind::Return: {
            pugi::xml_node node = appendNode(parent, "Return", stmt.loc, stmt.metadata);
            if (stmt.expr) {
                appendExprXml(node, *stmt.expr);
            }
            return;
        }
        case MirStmtKind::Block:
            appendBlockXml(parent, stmt);
            return;
    }
}

void appendExternals(pugi::xml_node module, const MirModule& mir) {
    pugi::xml_node externals = module.append_child("Externals");
    for (const FunctionInfo& fn : mir.externals) {
        pugi::xml_node ext = externals.append_child("Extern");
        ext.append_attribute("name").set_value(fn.name.c_str());
        ext.append_attribute("return").set_value(fn.returnType.str().c_str());
        ext.append_attribute("variadic").set_value(fn.variadic);
        if (fn.instrumentationBarrier) {
            ext.append_attribute("instrumentation_barrier").set_value(true);
        }
        for (const ParameterInfo& param : fn.params) {
            pugi::xml_node p = ext.append_child("Param");
            p.append_attribute("type").set_value(param.type.str().c_str());
        }
    }
}

}  // namespace

void writeMacroIrXml(std::ostream& out, const MirModule& mir) {
    pugi::xml_document document;
    pugi::xml_node declaration = document.append_child(pugi::node_declaration);
    declaration.append_attribute("version").set_value("1.0");
    declaration.append_attribute("encoding").set_value("UTF-8");

    pugi::xml_node module = document.append_child("MacroIR");
    module.append_attribute("source").set_value(mir.sourcePath.c_str());
    module.append_attribute("format").set_value("structured");
    addMetadata(module, mir.metadata);

    appendExternals(module, mir);

    pugi::xml_node globals = module.append_child("Globals");
    for (const MirDecl& global : mir.globals) {
        appendDeclXml(globals, global, "Global");
    }

    pugi::xml_node functions = module.append_child("Functions");
    for (const MirFunction& fn : mir.functions) {
        pugi::xml_node node = appendNode(functions, "Function", fn.loc, fn.metadata);
        node.append_attribute("name").set_value(fn.name.c_str());
        node.append_attribute("return").set_value(fn.returnType.str().c_str());
        if (fn.entryPoint) node.append_attribute("entry").set_value(true);
        pugi::xml_node paramsNode = node.append_child("Params");
        for (const ParameterInfo& param : fn.params) {
            pugi::xml_node p = paramsNode.append_child("Param");
            p.append_attribute("name").set_value(param.name.c_str());
            p.append_attribute("type").set_value(param.type.str().c_str());
        }
        if (fn.body) {
            appendStmtXml(node, *fn.body);
        }
    }

    document.save(out, "  ", pugi::format_default, pugi::encoding_utf8);
}

}  // namespace mc

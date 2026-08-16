#include "cfg_ir.h"

#include <ostream>

#include "pugixml.hpp"

namespace mc {

namespace {

std::string blockName(const CfgFunction& function, std::size_t id) {
  return function.blocks.at(id)->name;
}

void addLocation(pugi::xml_node node, SourceLocation loc) {
  node.append_attribute("line").set_value(loc.line);
  node.append_attribute("column").set_value(loc.column);
}

void addInstructionAttributes(pugi::xml_node node,
                              const CfgInstruction& instruction) {
  node.append_attribute("opcode").set_value(instruction.opcode.c_str());
  node.append_attribute("result").set_value(instruction.result.c_str());
  if (instruction.instrumentationBarrier) {
    node.append_attribute("instrumentation_barrier").set_value(true);
  }
}

std::string xmlTerminatorName(CfgTerminatorKind kind) {
  switch (kind) {
    case CfgTerminatorKind::None: return "none";
    case CfgTerminatorKind::Branch: return "branch";
    case CfgTerminatorKind::CondBranch: return "cond_branch";
    case CfgTerminatorKind::Return: return "return";
    case CfgTerminatorKind::Unreachable: return "unreachable";
  }
  return "unknown";
}

}  // namespace

void writeCfgXml(std::ostream& out, const CfgModule& module) {
  pugi::xml_document document;
  pugi::xml_node declaration = document.append_child(pugi::node_declaration);
  declaration.append_attribute("version").set_value("1.0");
  declaration.append_attribute("encoding").set_value("UTF-8");
  pugi::xml_node root = document.append_child("CfgIR");
  root.append_attribute("source").set_value(module.sourcePath.c_str());
  root.append_attribute("form").set_value("ssa");

  for (const CfgFunction& function : module.functions) {
    pugi::xml_node fn = root.append_child("Function");
    fn.append_attribute("name").set_value(function.name.c_str());
    fn.append_attribute("return").set_value(function.returnType.c_str());
    addLocation(fn, function.loc);
    pugi::xml_node params = fn.append_child("Params");
    for (const CfgParameter& param : function.params) {
      pugi::xml_node item = params.append_child("Param");
      item.append_attribute("name").set_value(param.sourceName.c_str());
      item.append_attribute("value").set_value(param.value.name.c_str());
      item.append_attribute("type").set_value(param.value.type.c_str());
    }
    if (!function.loops.empty()) {
      pugi::xml_node loops = fn.append_child("Loops");
      for (const CfgLoopInfo& loop : function.loops) {
        pugi::xml_node item = loops.append_child("Loop");
        item.append_attribute("header").set_value(blockName(function, loop.header).c_str());
        item.append_attribute("latch").set_value(blockName(function, loop.latch).c_str());
        if (loop.hasPreheader) {
          item.append_attribute("preheader")
              .set_value(blockName(function, loop.preheader).c_str());
        }
        for (std::size_t block : loop.blocks) {
          pugi::xml_node member = item.append_child("Member");
          member.append_attribute("block").set_value(blockName(function, block).c_str());
        }
        for (std::size_t exit : loop.exits) {
          pugi::xml_node exitNode = item.append_child("Exit");
          exitNode.append_attribute("block").set_value(blockName(function, exit).c_str());
        }
        if (!loop.inductionValue.empty()) {
          pugi::xml_node induction = item.append_child("Induction");
          induction.append_attribute("value").set_value(loop.inductionValue.c_str());
          induction.append_attribute("initial").set_value(loop.initialValue.name.c_str());
          induction.append_attribute("step").set_value(loop.step);
        }
        for (const std::string& value : loop.derivedInductions) {
          pugi::xml_node derived = item.append_child("DerivedInduction");
          derived.append_attribute("value").set_value(value.c_str());
        }
      }
    }
    for (const auto& blockPtr : function.blocks) {
      const CfgBlock& block = *blockPtr;
      pugi::xml_node blockNode = fn.append_child("Block");
      blockNode.append_attribute("id").set_value(block.id);
      blockNode.append_attribute("name").set_value(block.name.c_str());
      for (std::size_t predecessor : block.predecessors) {
        pugi::xml_node edge = blockNode.append_child("Predecessor");
        edge.append_attribute("block").set_value(blockName(function, predecessor).c_str());
      }
      for (const CfgPhi& phi : block.phis) {
        pugi::xml_node node = blockNode.append_child("Phi");
        node.append_attribute("result").set_value(phi.result.name.c_str());
        node.append_attribute("type").set_value(phi.result.type.c_str());
        addLocation(node, phi.loc);
        for (const CfgPhiIncoming& incoming : phi.incoming) {
          pugi::xml_node item = node.append_child("Incoming");
          item.append_attribute("value").set_value(incoming.value.name.c_str());
          item.append_attribute("block")
              .set_value(blockName(function, incoming.predecessor).c_str());
        }
      }
      if (block.id == 0) {
        for (const CfgInstruction& instruction : function.entryPrologue) {
          pugi::xml_node node = blockNode.append_child("Instruction");
          addInstructionAttributes(node, instruction);
          std::string text = formatCfgInstruction(instruction);
          node.text().set(text.c_str());
          addLocation(node, instruction.loc);
        }
      }
      for (const CfgInstruction& instruction : block.instructions) {
        pugi::xml_node node = blockNode.append_child("Instruction");
        addInstructionAttributes(node, instruction);
        std::string text = formatCfgInstruction(instruction);
        node.text().set(text.c_str());
        addLocation(node, instruction.loc);
      }
      pugi::xml_node term = blockNode.append_child("Terminator");
      term.append_attribute("kind").set_value(xmlTerminatorName(block.terminator.kind).c_str());
      if (block.terminator.condition.valid())
        term.append_attribute("condition").set_value(block.terminator.condition.name.c_str());
      if (block.terminator.kind == CfgTerminatorKind::Branch)
        term.append_attribute("target")
            .set_value(blockName(function, block.terminator.target).c_str());
      if (block.terminator.kind == CfgTerminatorKind::CondBranch) {
        term.append_attribute("true")
            .set_value(blockName(function, block.terminator.trueTarget).c_str());
        term.append_attribute("false")
            .set_value(blockName(function, block.terminator.falseTarget).c_str());
      }
      if (block.terminator.returnValue.valid())
        term.append_attribute("value").set_value(block.terminator.returnValue.name.c_str());
      addLocation(term, block.terminator.loc);
    }
  }
  document.save(out, "  ", pugi::format_default, pugi::encoding_utf8);
}

}  // namespace mc

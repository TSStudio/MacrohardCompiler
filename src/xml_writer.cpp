#include "xml_writer.h"

#include <ostream>

#include "pugixml.hpp"

namespace mc {

namespace {

void appendNode(pugi::xml_node parent, const AstNode& ast) {
  pugi::xml_node node = parent.append_child(ast.kind.c_str());
  node.append_attribute("line").set_value(ast.range.begin.line);
  node.append_attribute("column").set_value(ast.range.begin.column);
  node.append_attribute("end_line").set_value(ast.range.end.line);
  node.append_attribute("end_column").set_value(ast.range.end.column);
  for (const auto& attr : ast.attributes) {
    node.append_attribute(attr.first.c_str()).set_value(attr.second.c_str());
  }
  for (const auto& child : ast.children) {
    appendNode(node, *child);
  }
}

}  // namespace

void writeAstXml(std::ostream& out, const AstNode& root) {
  pugi::xml_document document;
  pugi::xml_node declaration = document.append_child(pugi::node_declaration);
  declaration.append_attribute("version").set_value("1.0");
  declaration.append_attribute("encoding").set_value("UTF-8");
  appendNode(document, root);
  document.save(out, "  ", pugi::format_default, pugi::encoding_utf8);
}

}  // namespace mc

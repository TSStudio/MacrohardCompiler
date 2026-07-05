#pragma once

#include <iosfwd>

#include "ast.h"

namespace mc {

void writeAstXml(std::ostream& out, const AstNode& root);

}  // namespace mc


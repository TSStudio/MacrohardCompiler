#include "diagnostic.h"

#include <sstream>

namespace mc {

CompileError::CompileError(std::string file, SourceLocation location,
                           const std::string& message)
    : std::runtime_error(format(file, location, message)) {}

std::string CompileError::format(const std::string& file, SourceLocation location,
                                 const std::string& message) {
  std::ostringstream out;
  out << file << ':' << location.line << ':' << location.column << ": " << message;
  return out.str();
}

}  // namespace mc


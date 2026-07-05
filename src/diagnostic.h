#pragma once

#include <stdexcept>
#include <string>

#include "source.h"

namespace mc {

class CompileError : public std::runtime_error {
 public:
  CompileError(std::string file, SourceLocation location, const std::string& message);

 private:
  static std::string format(const std::string& file, SourceLocation location,
                            const std::string& message);
};

}  // namespace mc


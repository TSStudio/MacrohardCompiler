#pragma once

#include <cstddef>
#include <string>

namespace mc {

struct SourceLocation {
  std::size_t offset = 0;
  int line = 1;
  int column = 1;
};

struct SourceRange {
  SourceLocation begin;
  SourceLocation end;
};

struct SourceFile {
  std::string path;
  std::string text;
};

}  // namespace mc


#pragma once

#include "cfg_ir.h"

namespace mc {

class CfgOptimizationPipeline {
 public:
  explicit CfgOptimizationPipeline(int optLevel) : optLevel_(optLevel) {}

  void run(CfgModule& module);

 private:
  int optLevel_ = 0;
};

}  // namespace mc

#include "cfg_ir.h"

#include "cfg_lowering_internal.h"

namespace mc {

CfgModule lowerStructuredMirToCfg(const MirModule& module) {
  cfg_detail::ModuleLowerer lowerer(module);
  CfgModule result = lowerer.run();
  verifyCfg(result);
  return result;
}

}  // namespace mc

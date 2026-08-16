#include "cfg_lowering_internal.h"

#include <algorithm>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "cfg_lowering_utils.h"
#include "finals_vector_syntax.h"

namespace mc::cfg_detail {

ConstAtom intAtom(std::int64_t value) {
  return {ScalarKind::Int, value, static_cast<double>(value), true};
}

ConstAtom floatAtom(double value) {
  double rounded = static_cast<double>(static_cast<float>(value));
  return {ScalarKind::Float, static_cast<std::int64_t>(rounded), rounded, true};
}

ConstAtom zeroAtom(ScalarKind scalar) {
  return scalar == ScalarKind::Float ? floatAtom(0.0) : intAtom(0);
}

ConstAtom castAtom(ConstAtom value, ScalarKind target) {
  if (!value.known) {
    return {};
  }
  if (target == ScalarKind::Float) {
    return floatAtom(value.scalar == ScalarKind::Float ? value.floating
                                                       : static_cast<double>(value.integer));
  }
  if (target == ScalarKind::Int) {
    return intAtom(value.scalar == ScalarKind::Float ? static_cast<std::int64_t>(value.floating)
                                                     : value.integer);
  }
  return value;
}

std::string atomText(ConstAtom atom, ScalarKind target) {
  atom = castAtom(atom, target);
  if (target == ScalarKind::Float) {
    return llvmFloatConstant(atom.floating);
  }
  return std::to_string(static_cast<std::int32_t>(atom.integer));
}

std::uint32_t atomBits(ConstAtom atom, ScalarKind target) {
  atom = castAtom(atom, target);
  if (target == ScalarKind::Float) {
    float value = static_cast<float>(atom.floating);
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
  }
  return static_cast<std::uint32_t>(static_cast<std::int32_t>(atom.integer));
}

void flattenInitializer(const MirInit& init, const Type& type,
                        std::vector<const MirExpr*>& slots, std::size_t level,
                        std::size_t base) {
  if (init.kind == MirInitKind::Expr) {
    if (base < slots.size()) {
      slots[base] = init.expr.get();
    }
    return;
  }

  std::size_t cursor = 0;
  std::size_t capacity = 1;
  for (std::size_t i = level; i < type.dims.size(); ++i) {
    capacity *= static_cast<std::size_t>(type.dims[i]);
  }
  std::size_t childSpan = 1;
  if (level + 1 < type.dims.size()) {
    for (std::size_t i = level + 1; i < type.dims.size(); ++i) {
      childSpan *= static_cast<std::size_t>(type.dims[i]);
    }
  }

  for (const auto& child : init.children) {
    if (cursor >= capacity) {
      break;
    }
    if (child->kind == MirInitKind::List && level < type.dims.size()) {
      if (childSpan > 1 && cursor % childSpan != 0) {
        cursor += childSpan - cursor % childSpan;
      }
      flattenInitializer(*child, type, slots, level + 1, base + cursor);
      cursor += childSpan;
    } else {
      flattenInitializer(*child, type, slots, type.dims.size(), base + cursor);
      ++cursor;
    }
  }
}

std::vector<const MirExpr*> initializerSlots(const MirDecl& decl) {
  std::vector<const MirExpr*> slots(elementCount(decl.type), nullptr);
  if (decl.init) {
    flattenInitializer(*decl.init, decl.type, slots, 0, 0);
  }
  return slots;
}

class ConstantEvaluator {
 public:
  explicit ConstantEvaluator(const std::unordered_map<std::string, GlobalData>& globals)
      : globals_(globals) {}

  ConstAtom eval(const MirExpr& expr) const {
    if (expr.kind == MirExprKind::Const) {
      return expr.type.scalar == ScalarKind::Float ? floatAtom(parseFloating(expr.value))
                                                   : intAtom(parseInteger(expr.value));
    }
    if (expr.kind == MirExprKind::Load && expr.address) {
      auto found = globals_.find(expr.address->name);
      if (found == globals_.end() || !found->second.isConst) {
        return {};
      }
      std::size_t flat = 0;
      for (std::size_t i = 0; i < expr.address->indices.size(); ++i) {
        ConstAtom index = eval(*expr.address->indices[i]);
        if (!index.known || i >= found->second.type.dims.size()) {
          return {};
        }
        flat *= static_cast<std::size_t>(found->second.type.dims[i]);
        flat += static_cast<std::size_t>(index.integer);
      }
      if (flat >= found->second.values.size()) {
        return {};
      }
      return found->second.values[flat];
    }
    if (expr.kind == MirExprKind::Unary && !expr.operands.empty()) {
      ConstAtom value = eval(*expr.operands.front());
      if (!value.known) {
        return {};
      }
      if (expr.op == "+") {
        return castAtom(value, expr.type.scalar);
      }
      if (expr.op == "-") {
        return value.scalar == ScalarKind::Float ? floatAtom(-value.floating)
                                                 : intAtom(-value.integer);
      }
      if (expr.op == "!") {
        double numeric = value.scalar == ScalarKind::Float ? value.floating
                                                            : static_cast<double>(value.integer);
        return intAtom(numeric == 0.0 ? 1 : 0);
      }
      return {};
    }
    if (expr.kind != MirExprKind::Binary || expr.operands.size() != 2) {
      return {};
    }

    ConstAtom lhs = eval(*expr.operands[0]);
    ConstAtom rhs = eval(*expr.operands[1]);
    if (!lhs.known || !rhs.known) {
      return {};
    }
    bool useFloat = lhs.scalar == ScalarKind::Float || rhs.scalar == ScalarKind::Float;
    double lf = lhs.scalar == ScalarKind::Float ? lhs.floating : static_cast<double>(lhs.integer);
    double rf = rhs.scalar == ScalarKind::Float ? rhs.floating : static_cast<double>(rhs.integer);
    std::int64_t li = lhs.scalar == ScalarKind::Float ? static_cast<std::int64_t>(lhs.floating)
                                                      : lhs.integer;
    std::int64_t ri = rhs.scalar == ScalarKind::Float ? static_cast<std::int64_t>(rhs.floating)
                                                      : rhs.integer;

    if (expr.op == "+") return useFloat ? floatAtom(lf + rf) : intAtom(li + ri);
    if (expr.op == "-") return useFloat ? floatAtom(lf - rf) : intAtom(li - ri);
    if (expr.op == "*") return useFloat ? floatAtom(lf * rf) : intAtom(li * ri);
    if (expr.op == "/") {
      if ((useFloat && rf == 0.0) || (!useFloat && ri == 0)) return {};
      return useFloat ? floatAtom(lf / rf) : intAtom(li / ri);
    }
    if (expr.op == "%") return ri == 0 ? ConstAtom{} : intAtom(li % ri);
    if (expr.op == "<") return intAtom(lf < rf);
    if (expr.op == ">") return intAtom(lf > rf);
    if (expr.op == "<=") return intAtom(lf <= rf);
    if (expr.op == ">=") return intAtom(lf >= rf);
    if (expr.op == "==") return intAtom(lf == rf);
    if (expr.op == "!=") return intAtom(lf != rf);
    if (expr.op == "&&") return intAtom(lf != 0.0 && rf != 0.0);
    if (expr.op == "||") return intAtom(lf != 0.0 || rf != 0.0);
    return {};
  }

 private:
  const std::unordered_map<std::string, GlobalData>& globals_;
};

std::string aggregateValue(const Type& type, const std::vector<ConstAtom>& values,
                           std::size_t level, std::size_t& offset) {
  if (level == type.dims.size()) {
    return atomText(values[offset++], type.scalar);
  }
  Type child = type;
  child.dims.erase(child.dims.begin(), child.dims.begin() + static_cast<std::ptrdiff_t>(level + 1));
  std::string childType = llvmObjectType(child);
  std::ostringstream out;
  out << '[';
  for (std::int64_t i = 0; i < type.dims[level]; ++i) {
    if (i != 0) out << ", ";
    out << childType << ' ' << aggregateValue(type, values, level + 1, offset);
  }
  out << ']';
  return out.str();
}

CfgModule ModuleLowerer::run() {
  result_.sourcePath = mir_.sourcePath;
  collectSignatures();
  lowerGlobals();
  lowerDeclarations();
  for (const MirFunction& function : mir_.functions) {
    FunctionLowerer lowerer(*this, function, globalBindings_, signatures_);
    result_.functions.push_back(lowerer.run());
  }
  if (usesMemset_) {
    result_.declarations.push_back(
        "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)");
  }
  return std::move(result_);
}

CfgValue ModuleLowerer::internString(const std::string& literal) {
  std::string decoded = decodeStringLiteral(literal);
  decoded.push_back('\0');
  std::string name = "@.str." + std::to_string(nextString_++);
  result_.strings.push_back({name, decoded});
  result_.stringDefinitions.push_back(
      name + " = private unnamed_addr constant [" +
      std::to_string(decoded.size()) + " x i8] c\"" +
      escapeLlvmString(decoded) + "\"");
  return {"ptr", name};
}

void ModuleLowerer::registerParallelRegion(CfgParallelRegion region) {
  for (const CfgParallelRegion& existing : result_.parallelRegions) {
    if (existing.name == region.name) return;
  }
  result_.parallelRegions.push_back(std::move(region));
}

void ModuleLowerer::collectSignatures() {
  for (const FunctionInfo& fn : mir_.externals) {
    Signature signature;
    signature.returnType = fn.returnType;
    signature.variadic = fn.variadic;
    signature.builtin = true;
    signature.instrumentationBarrier = fn.instrumentationBarrier;
    for (const ParameterInfo& param : fn.params) {
      signature.params.push_back(param.type);
    }
    signatures_[fn.name] = std::move(signature);
  }
  for (const MirFunction& fn : mir_.functions) {
    Signature signature;
    signature.returnType = fn.returnType;
    for (const ParameterInfo& param : fn.params) {
      signature.params.push_back(param.type);
    }
    signatures_[fn.name] = std::move(signature);
  }
}

void ModuleLowerer::lowerGlobals() {
  for (const MirDecl& decl : mir_.globals) {
    GlobalData data;
    data.type = decl.type;
    data.isConst = decl.isConst;
    std::size_t totalElements = elementCount(decl.type);
#if MC_FINAL_VEC_BRACE_INITIALIZER
    const bool vectorGlobal = decl.type.isVector();
    const std::size_t storedScalars =
        vectorGlobal ? decl.type.vectorLanes : totalElements;
#else
    const std::size_t storedScalars = totalElements;
#endif
    if (decl.init || !decl.type.isArray()) {
      data.values.assign(storedScalars, zeroAtom(decl.type.scalar));
    }
    if (decl.init) {
#if MC_FINAL_VEC_BRACE_INITIALIZER
      if (vectorGlobal) {
        if (decl.init->kind != MirInitKind::Expr || !decl.init->expr ||
            decl.init->expr->kind != MirExprKind::VectorConstruct ||
            decl.init->expr->operands.size() != decl.type.vectorLanes) {
          throw std::runtime_error("global vector initializer for `" + decl.name +
                                   "` is not a lane constructor");
        }
        ConstantEvaluator evaluator(globalData_);
        for (std::size_t lane = 0; lane < decl.type.vectorLanes; ++lane) {
          ConstAtom value = evaluator.eval(*decl.init->expr->operands[lane]);
          if (!value.known) {
            throw std::runtime_error("global vector initializer for `" + decl.name +
                                     "` is not constant during LLVM lowering");
          }
          data.values[lane] = castAtom(value, decl.type.scalar);
        }
      } else {
#endif
        std::vector<const MirExpr*> slots = initializerSlots(decl);
        ConstantEvaluator evaluator(globalData_);
        for (std::size_t i = 0; i < slots.size(); ++i) {
          if (slots[i] == nullptr) continue;
          ConstAtom value = evaluator.eval(*slots[i]);
          if (!value.known) {
            throw std::runtime_error("global initializer for `" + decl.name +
                                     "` is not constant during LLVM lowering");
          }
          data.values[i] = castAtom(value, decl.type.scalar);
        }
#if MC_FINAL_VEC_BRACE_INITIALIZER
      }
#endif
    }
    globalData_[decl.name] = data;

    CfgGlobal cfgGlobal;
    cfgGlobal.name = decl.name;
    cfgGlobal.type = decl.type;
    cfgGlobal.isConst = decl.isConst;
    cfgGlobal.elementCount = totalElements;

    Binding binding;
    binding.sourceName = decl.name;
    binding.type = decl.type;
    binding.storage = decl.type.isArray() ? BindingStorage::ArrayMemory
                                         : BindingStorage::ScalarMemory;
    binding.pointer = {"ptr", "@" + decl.name};
    globalBindings_[decl.name] = binding;

    bool allZero =
        !decl.init ||
        std::all_of(data.values.begin(), data.values.end(),
                    [](const ConstAtom& atom) {
                      return atom.scalar == ScalarKind::Float
                                 ? atom.floating == 0.0
                                 : atom.integer == 0;
                    });
    cfgGlobal.zeroInitialized = allZero;
    if (!allZero) {
      cfgGlobal.initializer.reserve(data.values.size());
      for (ConstAtom atom : data.values) {
        cfgGlobal.initializer.push_back(atomBits(atom, decl.type.scalar));
      }
    }
    result_.globals.push_back(std::move(cfgGlobal));

    std::string initializer;
#if MC_FINAL_VEC_BRACE_INITIALIZER
    if (vectorGlobal) {
      std::ostringstream vector;
      vector << '<';
      const std::string elementType = llvmScalarType(decl.type.scalar);
      for (std::size_t lane = 0; lane < data.values.size(); ++lane) {
        if (lane != 0) vector << ", ";
        vector << elementType << ' '
               << atomText(data.values[lane], decl.type.scalar);
      }
      vector << '>';
      initializer = vector.str();
    } else
#endif
    if (allZero && decl.type.isArray()) {
      initializer = "zeroinitializer";
    } else if (decl.type.isArray()) {
      std::size_t offset = 0;
      initializer = aggregateValue(decl.type, data.values, 0, offset);
    } else {
      initializer = atomText(data.values.front(), decl.type.scalar);
    }
    result_.globalDefinitions.push_back(
        "@" + decl.name + " = " + (decl.isConst ? "constant " : "global ") +
        llvmObjectType(decl.type) + " " + initializer);
  }
}

void ModuleLowerer::lowerDeclarations() {
  for (const FunctionInfo& fn : mir_.externals) {
    std::string name = fn.name;
    std::vector<Type> params;
    for (const ParameterInfo& param : fn.params) params.push_back(param.type);
    if (name == "starttime" || name == "stoptime") {
      name = name == "starttime" ? "_sysy_starttime" : "_sysy_stoptime";
      params = {Type::intType()};
    }
    std::ostringstream out;
    out << "declare " << llvmValueType(fn.returnType) << " @" << name
        << '(';
    for (std::size_t i = 0; i < params.size(); ++i) {
      if (i != 0) out << ", ";
      out << llvmParameterType(params[i]);
    }
    if (fn.variadic) {
      if (!params.empty()) out << ", ";
      out << "...";
    }
    out << ')';
    result_.declarations.push_back(out.str());
  }
}

}  // namespace mc::cfg_detail

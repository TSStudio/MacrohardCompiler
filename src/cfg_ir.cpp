#include "cfg_ir.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "pugixml.hpp"

namespace mc {

namespace {

std::string llvmScalarType(ScalarKind scalar) {
  switch (scalar) {
    case ScalarKind::Void:
      return "void";
    case ScalarKind::Int:
      return "i32";
    case ScalarKind::Float:
      return "float";
    case ScalarKind::String:
      return "ptr";
    case ScalarKind::Invalid:
      break;
  }
  throw std::runtime_error("cannot lower invalid type to LLVM IR");
}

std::string llvmObjectType(const Type& type) {
  std::string result = llvmScalarType(type.scalar);
  for (auto it = type.dims.rbegin(); it != type.dims.rend(); ++it) {
    if (*it < 0) {
      throw std::runtime_error("unsized array cannot be used as an LLVM object type");
    }
    result = "[" + std::to_string(*it) + " x " + result + "]";
  }
  return result;
}

std::string llvmParameterType(const Type& type) {
  return type.isArray() || type.scalar == ScalarKind::String ? "ptr" : llvmScalarType(type.scalar);
}

Type scalarTypeOf(const Type& type) {
  Type result = type;
  result.dims.clear();
  return result;
}

std::size_t elementCount(const Type& type) {
  std::size_t result = 1;
  for (std::int64_t dim : type.dims) {
    if (dim < 0) {
      throw std::runtime_error("cannot determine size of unsized array");
    }
    result *= static_cast<std::size_t>(dim);
  }
  return result;
}

std::size_t byteSize(const Type& type) {
  return elementCount(type) * 4;
}

std::int64_t parseInteger(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  long long value = std::strtoll(text.c_str(), &end, 0);
  if (errno != 0 || end == text.c_str()) {
    throw std::runtime_error("invalid integer literal in MIR: " + text);
  }
  return static_cast<std::int64_t>(value);
}

double parseFloating(const std::string& text) {
  errno = 0;
  char* end = nullptr;
  double value = std::strtod(text.c_str(), &end);
  if (errno != 0 || end == text.c_str()) {
    throw std::runtime_error("invalid floating literal in MIR: " + text);
  }
  return value;
}

std::string llvmFloatConstant(double value) {
  float rounded = static_cast<float>(value);
  double widened = static_cast<double>(rounded);
  std::uint64_t bits = 0;
  static_assert(sizeof(bits) == sizeof(widened), "unexpected double representation");
  std::memcpy(&bits, &widened, sizeof(bits));
  std::ostringstream out;
  out << "0x" << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << bits;
  return out.str();
}

std::string escapeLlvmString(const std::string& text) {
  std::ostringstream out;
  for (unsigned char ch : text) {
    if (ch >= 32 && ch <= 126 && ch != '"' && ch != '\\') {
      out << static_cast<char>(ch);
    } else {
      out << '\\' << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
          << static_cast<unsigned>(ch) << std::dec;
    }
  }
  return out.str();
}

std::string decodeStringLiteral(const std::string& literal) {
  std::string result;
  std::size_t begin = !literal.empty() && literal.front() == '"' ? 1 : 0;
  std::size_t end = literal.size() > begin && literal.back() == '"' ? literal.size() - 1
                                                                     : literal.size();
  for (std::size_t i = begin; i < end; ++i) {
    char ch = literal[i];
    if (ch != '\\' || i + 1 >= end) {
      result.push_back(ch);
      continue;
    }
    char escaped = literal[++i];
    switch (escaped) {
      case 'n':
        result.push_back('\n');
        break;
      case 't':
        result.push_back('\t');
        break;
      case 'r':
        result.push_back('\r');
        break;
      case '0':
        result.push_back('\0');
        break;
      case '\\':
        result.push_back('\\');
        break;
      case '"':
        result.push_back('"');
        break;
      default:
        result.push_back(escaped);
        break;
    }
  }
  return result;
}

std::string xmlTerminatorName(CfgTerminatorKind kind) {
  switch (kind) {
    case CfgTerminatorKind::None:
      return "none";
    case CfgTerminatorKind::Branch:
      return "br";
    case CfgTerminatorKind::CondBranch:
      return "condbr";
    case CfgTerminatorKind::Return:
      return "return";
    case CfgTerminatorKind::Unreachable:
      return "unreachable";
  }
  return "none";
}

struct ConstAtom {
  ScalarKind scalar = ScalarKind::Invalid;
  std::int64_t integer = 0;
  double floating = 0.0;
  bool known = false;
};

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

struct GlobalData {
  Type type;
  bool isConst = false;
  std::vector<ConstAtom> values;
};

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

struct Signature {
  Type returnType;
  std::vector<Type> params;
  bool variadic = false;
  bool builtin = false;
};

enum class BindingStorage {
  ScalarSsa,
  ScalarMemory,
  ArrayMemory,
};

struct Binding {
  std::string sourceName;
  Type type;
  BindingStorage storage = BindingStorage::ScalarSsa;
  int variable = -1;
  CfgValue pointer;
  bool parameterArray = false;
};

class ModuleLowerer;

class FunctionLowerer {
 public:
  FunctionLowerer(ModuleLowerer& owner, const MirFunction& mir,
                  const std::unordered_map<std::string, Binding>& globals,
                  const std::unordered_map<std::string, Signature>& signatures);

  CfgFunction run();

 private:
  struct LoopTargets {
    std::size_t breakTarget = 0;
    std::size_t continueTarget = 0;
  };

  struct AddressResult {
    CfgValue pointer;
    Type pointeeType;
    bool bareParameterArray = false;
  };

  ModuleLowerer& owner_;
  const MirFunction& mir_;
  const std::unordered_map<std::string, Binding>& globals_;
  const std::unordered_map<std::string, Signature>& signatures_;
  CfgFunction function_;
  std::optional<std::size_t> current_;
  std::vector<std::unordered_map<std::string, Binding>> scopes_;
  std::vector<LoopTargets> loops_;
  std::unordered_map<int, std::unordered_map<std::size_t, CfgValue>> definitions_;
  std::vector<std::unordered_map<int, std::size_t>> incompletePhis_;
  int nextVariable_ = 0;
  std::size_t nextValue_ = 0;
  std::size_t nextBlock_ = 0;

  CfgBlock& block(std::size_t id) { return *function_.blocks.at(id); }
  const CfgBlock& block(std::size_t id) const { return *function_.blocks.at(id); }
  CfgBlock& currentBlock();
  std::size_t createBlock(const std::string& hint);
  std::string freshValue();
  CfgValue emitValue(const std::string& type, const std::string& opcode,
                     const std::string& rhs, SourceLocation loc);
  void emitVoid(const std::string& opcode, const std::string& text, SourceLocation loc);
  CfgInstruction& lastInstruction() { return currentBlock().instructions.back(); }
  void addEdge(std::size_t from, std::size_t to);
  void emitBranch(std::size_t target, SourceLocation loc);
  void emitCondBranch(CfgValue condition, std::size_t trueTarget,
                      std::size_t falseTarget, SourceLocation loc);
  void emitReturn(CfgValue value, SourceLocation loc);

  void sealBlock(std::size_t id);
  CfgValue addPhi(std::size_t blockId, int variable, const std::string& type,
                  SourceLocation loc, bool incomplete);
  CfgValue readVariable(int variable, const std::string& type, std::size_t blockId,
                        SourceLocation loc);
  void writeVariable(int variable, std::size_t blockId, CfgValue value);

  void pushScope();
  void popScope();
  const Binding* lookup(const std::string& name) const;
  void bind(Binding binding);

  CfgValue lowerExpr(const MirExpr& expr);
  bool isSpeculatableIntegerExpr(const MirExpr& expr) const;
  CfgValue lowerBinary(const MirExpr& expr, CfgValue lhs);
  CfgValue lowerLogical(const MirExpr& expr, CfgValue lhs);
  CfgValue lowerCall(const MirExpr& expr);
  AddressResult lowerAddress(const MirAddress& address);
  CfgValue decayAddress(const MirExpr& expr, AddressResult address);
  CfgValue castTo(CfgValue value, const std::string& target, SourceLocation loc);
  CfgValue toBoolean(CfgValue value, SourceLocation loc);
  CfgValue booleanAsInt(CfgValue value, SourceLocation loc);
  CfgValue zeroValue(const Type& type) const;

  void lowerStmt(const MirStmt& stmt);
  void lowerBlock(const MirStmt& stmt);
  void lowerLocal(const MirDecl& decl);
  void lowerIf(const MirStmt& stmt);
  void lowerWhile(const MirStmt& stmt);
  void lowerVectorMulAdd(const MirStmt& stmt);
  void lowerVectorFill(const MirStmt& stmt);
  void lowerVectorAxpy(const MirStmt& stmt);
  void lowerVectorDivAdd(const MirStmt& stmt);
  void lowerParallelFor(const MirStmt& stmt);
  void initializeArray(const Binding& binding, const MirDecl& decl);
  CfgValue elementPointer(const Binding& binding, const std::vector<CfgValue>& indices,
                          SourceLocation loc);
};

class ModuleLowerer {
 public:
  explicit ModuleLowerer(const MirModule& mir) : mir_(mir) {}

  CfgModule run() {
    result_.sourcePath = mir_.sourcePath;
    collectSignatures();
    lowerGlobals();
    lowerDeclarations();
    for (const MirFunction& function : mir_.functions) {
      FunctionLowerer lowerer(*this, function, globalBindings_, signatures_);
      result_.functions.push_back(lowerer.run());
    }
    if (usesMemset_) {
      result_.declarations.push_back("declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)");
    }
    return std::move(result_);
  }

  CfgValue internString(const std::string& literal) {
    std::string decoded = decodeStringLiteral(literal);
    decoded.push_back('\0');
    std::string name = "@.str." + std::to_string(nextString_++);
    result_.strings.push_back({name, decoded});
    result_.stringDefinitions.push_back(
        name + " = private unnamed_addr constant [" + std::to_string(decoded.size()) +
        " x i8] c\"" + escapeLlvmString(decoded) + "\"");
    return {"ptr", name};
  }

  void requireMemset() { usesMemset_ = true; }

  void registerParallelRegion(CfgParallelRegion region) {
    for (const CfgParallelRegion& existing : result_.parallelRegions) {
      if (existing.name == region.name) return;
    }
    result_.parallelRegions.push_back(std::move(region));
  }

 private:
  const MirModule& mir_;
  CfgModule result_;
  std::unordered_map<std::string, Signature> signatures_;
  std::unordered_map<std::string, Binding> globalBindings_;
  std::unordered_map<std::string, GlobalData> globalData_;
  std::size_t nextString_ = 0;
  bool usesMemset_ = false;

  void collectSignatures() {
    for (const FunctionInfo& fn : mir_.externals) {
      Signature signature;
      signature.returnType = fn.returnType;
      signature.variadic = fn.variadic;
      signature.builtin = true;
      for (const ParameterInfo& param : fn.params) signature.params.push_back(param.type);
      signatures_[fn.name] = std::move(signature);
    }
    for (const MirFunction& fn : mir_.functions) {
      Signature signature;
      signature.returnType = fn.returnType;
      for (const ParameterInfo& param : fn.params) signature.params.push_back(param.type);
      signatures_[fn.name] = std::move(signature);
    }
  }

  void lowerGlobals() {
    for (const MirDecl& decl : mir_.globals) {
      GlobalData data;
      data.type = decl.type;
      data.isConst = decl.isConst;
      std::size_t totalElements = elementCount(decl.type);
      if (decl.init || !decl.type.isArray()) {
        data.values.assign(totalElements, zeroAtom(decl.type.scalar));
      }
      if (decl.init) {
        std::vector<const MirExpr*> slots = initializerSlots(decl);
        ConstantEvaluator evaluator(globalData_);
        for (std::size_t i = 0; i < slots.size(); ++i) {
          if (slots[i] != nullptr) {
            ConstAtom value = evaluator.eval(*slots[i]);
            if (!value.known) {
              throw std::runtime_error("global initializer for `" + decl.name +
                                       "` is not constant during LLVM lowering");
            }
            data.values[i] = castAtom(value, decl.type.scalar);
          }
        }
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

      bool allZero = !decl.init ||
                     std::all_of(data.values.begin(), data.values.end(), [](const ConstAtom& atom) {
                       return atom.scalar == ScalarKind::Float ? atom.floating == 0.0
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
      if (allZero && decl.type.isArray()) {
        initializer = "zeroinitializer";
      } else if (decl.type.isArray()) {
        std::size_t offset = 0;
        initializer = aggregateValue(decl.type, data.values, 0, offset);
      } else {
        initializer = atomText(data.values.front(), decl.type.scalar);
      }
      result_.globalDefinitions.push_back("@" + decl.name + " = " +
                                          (decl.isConst ? "constant " : "global ") +
                                          llvmObjectType(decl.type) + " " + initializer);
    }
  }

  void lowerDeclarations() {
    for (const FunctionInfo& fn : mir_.externals) {
      std::string name = fn.name;
      std::vector<Type> params;
      for (const ParameterInfo& param : fn.params) params.push_back(param.type);
      if (name == "starttime" || name == "stoptime") {
        name = name == "starttime" ? "_sysy_starttime" : "_sysy_stoptime";
        params = {Type::intType()};
      }
      std::ostringstream out;
      out << "declare " << llvmScalarType(fn.returnType.scalar) << " @" << name << '(';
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

  friend class FunctionLowerer;
};

FunctionLowerer::FunctionLowerer(
    ModuleLowerer& owner, const MirFunction& mir,
    const std::unordered_map<std::string, Binding>& globals,
    const std::unordered_map<std::string, Signature>& signatures)
    : owner_(owner), mir_(mir), globals_(globals), signatures_(signatures) {
  function_.loc = mir.loc;
  function_.name = mir.name;
  function_.returnType = llvmScalarType(mir.returnType.scalar);
  incompletePhis_.reserve(16);
}

CfgBlock& FunctionLowerer::currentBlock() {
  if (!current_) throw std::runtime_error("attempted to emit into a terminated CFG path");
  return block(*current_);
}

std::size_t FunctionLowerer::createBlock(const std::string& hint) {
  std::size_t id = function_.blocks.size();
  auto result = std::make_unique<CfgBlock>();
  result->id = id;
  result->name = hint == "entry" ? "entry" : hint + "." + std::to_string(nextBlock_++);
  function_.blocks.push_back(std::move(result));
  incompletePhis_.emplace_back();
  return id;
}

std::string FunctionLowerer::freshValue() {
  return "%v" + std::to_string(nextValue_++);
}

CfgValue FunctionLowerer::emitValue(const std::string& type, const std::string& opcode,
                                    const std::string& rhs, SourceLocation loc) {
  CfgValue value{type, freshValue()};
  CfgInstruction instruction;
  instruction.loc = loc;
  instruction.result = value.name;
  instruction.opcode = opcode;
  instruction.llvmText = value.name + " = " + rhs;
  instruction.resultValue = value;
  currentBlock().instructions.push_back(std::move(instruction));
  return value;
}

void FunctionLowerer::emitVoid(const std::string& opcode, const std::string& text,
                               SourceLocation loc) {
  CfgInstruction instruction;
  instruction.loc = loc;
  instruction.opcode = opcode;
  instruction.llvmText = text;
  currentBlock().instructions.push_back(std::move(instruction));
}

void FunctionLowerer::addEdge(std::size_t from, std::size_t to) {
  auto& successors = block(from).successors;
  if (std::find(successors.begin(), successors.end(), to) == successors.end()) {
    successors.push_back(to);
  }
  auto& predecessors = block(to).predecessors;
  if (std::find(predecessors.begin(), predecessors.end(), from) == predecessors.end()) {
    predecessors.push_back(from);
  }
}

void FunctionLowerer::emitBranch(std::size_t target, SourceLocation loc) {
  std::size_t from = *current_;
  block(from).terminator.kind = CfgTerminatorKind::Branch;
  block(from).terminator.loc = loc;
  block(from).terminator.target = target;
  addEdge(from, target);
  current_.reset();
}

void FunctionLowerer::emitCondBranch(CfgValue condition, std::size_t trueTarget,
                                     std::size_t falseTarget, SourceLocation loc) {
  std::size_t from = *current_;
  CfgTerminator& term = block(from).terminator;
  term.kind = CfgTerminatorKind::CondBranch;
  term.loc = loc;
  term.condition = std::move(condition);
  term.trueTarget = trueTarget;
  term.falseTarget = falseTarget;
  addEdge(from, trueTarget);
  addEdge(from, falseTarget);
  current_.reset();
}

void FunctionLowerer::emitReturn(CfgValue value, SourceLocation loc) {
  CfgTerminator& term = currentBlock().terminator;
  term.kind = CfgTerminatorKind::Return;
  term.loc = loc;
  term.returnValue = std::move(value);
  current_.reset();
}

CfgValue FunctionLowerer::addPhi(std::size_t blockId, int variable,
                                 const std::string& type, SourceLocation loc,
                                 bool incomplete) {
  CfgPhi phi;
  phi.loc = loc;
  phi.result = {type, freshValue()};
  block(blockId).phis.push_back(std::move(phi));
  std::size_t index = block(blockId).phis.size() - 1;
  CfgValue result = block(blockId).phis[index].result;
  writeVariable(variable, blockId, result);
  if (incomplete) incompletePhis_[blockId][variable] = index;
  return result;
}

CfgValue FunctionLowerer::readVariable(int variable, const std::string& type,
                                       std::size_t blockId, SourceLocation loc) {
  auto variableIt = definitions_.find(variable);
  if (variableIt != definitions_.end()) {
    auto blockIt = variableIt->second.find(blockId);
    if (blockIt != variableIt->second.end()) return blockIt->second;
  }

  CfgBlock& target = block(blockId);
  if (!target.sealed) {
    return addPhi(blockId, variable, type, loc, true);
  }
  if (target.predecessors.empty()) {
    CfgValue undef{type, "undef"};
    writeVariable(variable, blockId, undef);
    return undef;
  }
  if (target.predecessors.size() == 1) {
    CfgValue value = readVariable(variable, type, target.predecessors.front(), loc);
    writeVariable(variable, blockId, value);
    return value;
  }

  CfgValue result = addPhi(blockId, variable, type, loc, false);
  CfgPhi& phi = target.phis.back();
  for (std::size_t predecessor : target.predecessors) {
    phi.incoming.push_back({readVariable(variable, type, predecessor, loc), predecessor});
  }
  return result;
}

void FunctionLowerer::writeVariable(int variable, std::size_t blockId, CfgValue value) {
  definitions_[variable][blockId] = std::move(value);
}

void FunctionLowerer::sealBlock(std::size_t id) {
  CfgBlock& target = block(id);
  if (target.sealed) return;
  target.sealed = true;
  auto incomplete = std::move(incompletePhis_[id]);
  incompletePhis_[id].clear();
  for (const auto& item : incomplete) {
    int variable = item.first;
    CfgPhi& phi = target.phis.at(item.second);
    for (std::size_t predecessor : target.predecessors) {
      phi.incoming.push_back(
          {readVariable(variable, phi.result.type, predecessor, phi.loc), predecessor});
    }
  }
}

void FunctionLowerer::pushScope() { scopes_.emplace_back(); }

void FunctionLowerer::popScope() { scopes_.pop_back(); }

const Binding* FunctionLowerer::lookup(const std::string& name) const {
  for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
    auto found = it->find(name);
    if (found != it->end()) return &found->second;
  }
  auto found = globals_.find(name);
  return found == globals_.end() ? nullptr : &found->second;
}

void FunctionLowerer::bind(Binding binding) {
  scopes_.back().emplace(binding.sourceName, std::move(binding));
}

CfgValue FunctionLowerer::zeroValue(const Type& type) const {
  return type.scalar == ScalarKind::Float ? CfgValue{"float", llvmFloatConstant(0.0)}
                                          : CfgValue{"i32", "0"};
}

CfgValue FunctionLowerer::castTo(CfgValue value, const std::string& target,
                                 SourceLocation loc) {
  if (value.type == target) return value;
  if (value.type == "i32" && target == "float") {
    CfgValue result = emitValue("float", "sitofp", "sitofp i32 " + value.name + " to float", loc);
    lastInstruction().operands = {value};
    return result;
  }
  if (value.type == "float" && target == "i32") {
    CfgValue result = emitValue("i32", "fptosi", "fptosi float " + value.name + " to i32", loc);
    lastInstruction().operands = {value};
    return result;
  }
  if (value.type == "i1" && target == "i32") {
    CfgValue result = emitValue("i32", "zext", "zext i1 " + value.name + " to i32", loc);
    lastInstruction().operands = {value};
    return result;
  }
  if (value.type == "float" && target == "double") {
    CfgValue result = emitValue("double", "fpext", "fpext float " + value.name + " to double", loc);
    lastInstruction().operands = {value};
    return result;
  }
  throw std::runtime_error("unsupported LLVM conversion from " + value.type + " to " + target);
}

CfgValue FunctionLowerer::toBoolean(CfgValue value, SourceLocation loc) {
  if (value.type == "i1") return value;
  if (value.type == "float") {
    CfgValue zero{"float", llvmFloatConstant(0.0)};
    CfgValue result = emitValue("i1", "fcmp", "fcmp une float " + value.name + ", " +
                                                  zero.name, loc);
    lastInstruction().operands = {value, zero};
    lastInstruction().symbol = "une";
    return result;
  }
  if (value.type == "i32") {
    CfgValue zero{"i32", "0"};
    CfgValue result = emitValue("i1", "icmp", "icmp ne i32 " + value.name + ", 0", loc);
    lastInstruction().operands = {value, zero};
    lastInstruction().symbol = "ne";
    return result;
  }
  throw std::runtime_error("non-numeric value used as condition");
}

CfgValue FunctionLowerer::booleanAsInt(CfgValue value, SourceLocation loc) {
  return castTo(toBoolean(std::move(value), loc), "i32", loc);
}

FunctionLowerer::AddressResult FunctionLowerer::lowerAddress(const MirAddress& address) {
  const Binding* binding = lookup(address.name);
  if (binding == nullptr) {
    throw std::runtime_error("unknown MIR address `" + address.name + "`");
  }
  std::vector<CfgValue> indices;
  for (const auto& index : address.indices) {
    indices.push_back(castTo(lowerExpr(*index), "i32", index->loc));
  }

  if (binding->storage == BindingStorage::ScalarSsa) {
    if (!indices.empty()) throw std::runtime_error("scalar SSA value indexed as an array");
    return {{}, binding->type, false};
  }
  if (indices.empty()) {
    return {binding->pointer, address.type, binding->parameterArray};
  }
  return {elementPointer(*binding, indices, address.loc), address.type, false};
}

CfgValue FunctionLowerer::elementPointer(const Binding& binding,
                                         const std::vector<CfgValue>& indices,
                                         SourceLocation loc) {
  Type sourceType = binding.type;
  CfgValue pointer = binding.pointer;
  std::size_t firstRegularIndex = 0;
  if (binding.parameterArray) {
    sourceType.dims.erase(sourceType.dims.begin());
    CfgValue result = emitValue("ptr", "getelementptr",
                                "getelementptr inbounds " + llvmObjectType(sourceType) +
                                    ", ptr " + pointer.name + ", i32 " + indices.front().name,
                                loc);
    lastInstruction().operands = {pointer, indices.front()};
    lastInstruction().objectType = sourceType;
    lastInstruction().flag = true;
    pointer = result;
    firstRegularIndex = 1;
  }
  for (std::size_t i = firstRegularIndex; i < indices.size(); ++i) {
    CfgValue result = emitValue("ptr", "getelementptr",
                                "getelementptr inbounds " + llvmObjectType(sourceType) +
                                    ", ptr " + pointer.name + ", i32 0, i32 " +
                                    indices[i].name,
                                loc);
    lastInstruction().operands = {pointer, indices[i]};
    lastInstruction().objectType = sourceType;
    lastInstruction().flag = false;
    pointer = result;
    if (!sourceType.dims.empty()) sourceType.dims.erase(sourceType.dims.begin());
  }
  return pointer;
}

CfgValue FunctionLowerer::decayAddress(const MirExpr& expr, AddressResult address) {
  if (address.bareParameterArray) return address.pointer;
  if (!expr.type.isArray()) return address.pointer;
  std::string objectType = llvmObjectType(expr.type);
  CfgValue result = emitValue("ptr", "getelementptr",
                              "getelementptr inbounds " + objectType + ", ptr " +
                                  address.pointer.name + ", i32 0, i32 0",
                              expr.loc);
  lastInstruction().operands = {address.pointer, {"i32", "0"}};
  lastInstruction().objectType = expr.type;
  lastInstruction().flag = false;
  return result;
}

CfgValue FunctionLowerer::lowerLogical(const MirExpr& expr, CfgValue lhs) {
  lhs = toBoolean(std::move(lhs), expr.operands[0]->loc);
  std::size_t lhsBlock = *current_;
  std::size_t rhsBlock = createBlock(expr.op == "&&" ? "land.rhs" : "lor.rhs");
  std::size_t mergeBlock = createBlock(expr.op == "&&" ? "land.end" : "lor.end");
  if (expr.op == "&&") {
    emitCondBranch(lhs, rhsBlock, mergeBlock, expr.loc);
  } else {
    emitCondBranch(lhs, mergeBlock, rhsBlock, expr.loc);
  }

  sealBlock(rhsBlock);
  current_ = rhsBlock;
  CfgValue rhs = booleanAsInt(lowerExpr(*expr.operands[1]), expr.operands[1]->loc);
  std::size_t rhsEnd = *current_;
  emitBranch(mergeBlock, expr.loc);

  sealBlock(mergeBlock);
  current_ = mergeBlock;
  CfgPhi phi;
  phi.loc = expr.loc;
  phi.result = {"i32", freshValue()};
  phi.incoming.push_back({{"i32", expr.op == "&&" ? "0" : "1"}, lhsBlock});
  phi.incoming.push_back({rhs, rhsEnd});
  block(mergeBlock).phis.push_back(std::move(phi));
  return block(mergeBlock).phis.back().result;
}

CfgValue FunctionLowerer::lowerBinary(const MirExpr& expr, CfgValue lhs) {
  if (expr.op == "&&" || expr.op == "||") {
    return lowerLogical(expr, std::move(lhs));
  }
  CfgValue rhs = lowerExpr(*expr.operands[1]);
  bool comparison = expr.op == "==" || expr.op == "!=" || expr.op == "<" ||
                    expr.op == ">" || expr.op == "<=" || expr.op == ">=";
  std::string operandType = lhs.type == "float" || rhs.type == "float" ? "float" : "i32";
  lhs = castTo(std::move(lhs), operandType, expr.loc);
  rhs = castTo(std::move(rhs), operandType, expr.loc);
  if (comparison) {
    std::string predicate;
    if (operandType == "float") {
      if (expr.op == "==") predicate = "oeq";
      if (expr.op == "!=") predicate = "une";
      if (expr.op == "<") predicate = "olt";
      if (expr.op == ">") predicate = "ogt";
      if (expr.op == "<=") predicate = "ole";
      if (expr.op == ">=") predicate = "oge";
      CfgValue cmp = emitValue("i1", "fcmp", "fcmp " + predicate + " float " + lhs.name +
                                                    ", " + rhs.name, expr.loc);
      lastInstruction().operands = {lhs, rhs};
      lastInstruction().symbol = predicate;
      return castTo(std::move(cmp), "i32", expr.loc);
    }
    if (expr.op == "==") predicate = "eq";
    if (expr.op == "!=") predicate = "ne";
    if (expr.op == "<") predicate = "slt";
    if (expr.op == ">") predicate = "sgt";
    if (expr.op == "<=") predicate = "sle";
    if (expr.op == ">=") predicate = "sge";
    CfgValue cmp = emitValue("i1", "icmp", "icmp " + predicate + " i32 " + lhs.name +
                                                  ", " + rhs.name, expr.loc);
    lastInstruction().operands = {lhs, rhs};
    lastInstruction().symbol = predicate;
    return castTo(std::move(cmp), "i32", expr.loc);
  }

  std::string opcode;
  if (operandType == "float") {
    if (expr.op == "+") opcode = "fadd";
    if (expr.op == "-") opcode = "fsub";
    if (expr.op == "*") opcode = "fmul";
    if (expr.op == "/") opcode = "fdiv";
  } else {
    if (expr.op == "+") opcode = "add";
    if (expr.op == "-") opcode = "sub";
    if (expr.op == "*") opcode = "mul";
    if (expr.op == "/") opcode = "sdiv";
    if (expr.op == "%") opcode = "srem";
    if (expr.op == "&") opcode = "and";
    if (expr.op == "|") opcode = "or";
    if (expr.op == "^") opcode = "xor";
    if (expr.op == ">>") opcode = "ashr";
  }
  if (opcode.empty()) {
    throw std::runtime_error("unsupported MIR binary operator `" + expr.op + "`");
  }
  CfgValue result = emitValue(operandType, opcode,
                              opcode + " " + operandType + " " + lhs.name + ", " + rhs.name,
                              expr.loc);
  lastInstruction().operands = {lhs, rhs};
  if (opcode == "sdiv" &&
      expr.metadata.find("exact_power_of_two_division") != expr.metadata.end()) {
    lastInstruction().flag = true;
  }
  return result;
}

CfgValue FunctionLowerer::lowerCall(const MirExpr& expr) {
  auto found = signatures_.find(expr.callee);
  if (found == signatures_.end()) {
    throw std::runtime_error("unknown MIR callee `" + expr.callee + "`");
  }
  const Signature& signature = found->second;
  std::vector<CfgValue> args;
  for (std::size_t i = 0; i < expr.operands.size(); ++i) {
    CfgValue value = lowerExpr(*expr.operands[i]);
    if (i < signature.params.size()) {
      value = castTo(std::move(value), llvmParameterType(signature.params[i]),
                     expr.operands[i]->loc);
    } else if (value.type == "float") {
      value = castTo(std::move(value), "double", expr.operands[i]->loc);
    }
    args.push_back(std::move(value));
  }

  std::string callee = expr.callee;
  if (callee == "starttime" || callee == "stoptime") {
    callee = callee == "starttime" ? "_sysy_starttime" : "_sysy_stoptime";
    args.push_back({"i32", std::to_string(expr.loc.line)});
  }
  std::ostringstream call;
  call << "call " << llvmScalarType(signature.returnType.scalar) << " @" << callee << '(';
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i != 0) call << ", ";
    call << args[i].type << ' ' << args[i].name;
  }
  call << ')';
  if (signature.returnType.isVoid()) {
    emitVoid("call", call.str(), expr.loc);
    lastInstruction().operands = args;
    lastInstruction().symbol = callee;
    return {"void", "void"};
  }
  CfgValue result =
      emitValue(llvmScalarType(signature.returnType.scalar), "call", call.str(), expr.loc);
  lastInstruction().operands = args;
  lastInstruction().symbol = callee;
  return result;
}

bool FunctionLowerer::isSpeculatableIntegerExpr(const MirExpr& expr) const {
  if (expr.type.scalar != ScalarKind::Int) return false;
  switch (expr.kind) {
    case MirExprKind::Const:
      return true;
    case MirExprKind::Load: {
      if (!expr.address || !expr.address->indices.empty()) return false;
      const Binding* binding = lookup(expr.address->name);
      return binding && binding->storage == BindingStorage::ScalarSsa;
    }
    case MirExprKind::Unary:
      return expr.operands.size() == 1 &&
             isSpeculatableIntegerExpr(*expr.operands.front());
    case MirExprKind::Binary:
      if (expr.op == "/" || expr.op == "%" || expr.op == "&&" || expr.op == "||" ||
          expr.operands.size() != 2) {
        return false;
      }
      return isSpeculatableIntegerExpr(*expr.operands[0]) &&
             isSpeculatableIntegerExpr(*expr.operands[1]);
    case MirExprKind::Select:
      return expr.operands.size() == 3 &&
             isSpeculatableIntegerExpr(*expr.operands[0]) &&
             isSpeculatableIntegerExpr(*expr.operands[1]) &&
             isSpeculatableIntegerExpr(*expr.operands[2]);
    case MirExprKind::CountTrailingZeros:
      return expr.operands.size() == 1 &&
             isSpeculatableIntegerExpr(*expr.operands.front());
    default:
      return false;
  }
}

CfgValue FunctionLowerer::lowerExpr(const MirExpr& expr) {
  switch (expr.kind) {
    case MirExprKind::Const:
      if (expr.type.scalar == ScalarKind::Float) {
        return {"float", llvmFloatConstant(parseFloating(expr.value))};
      }
      return {"i32", std::to_string(static_cast<std::int32_t>(parseInteger(expr.value)))};
    case MirExprKind::String:
      return owner_.internString(expr.value);
    case MirExprKind::Address:
      if (!expr.address) throw std::runtime_error("MIR Address expression has no address");
      return decayAddress(expr, lowerAddress(*expr.address));
    case MirExprKind::Load: {
      if (!expr.address) throw std::runtime_error("MIR Load expression has no address");
      const Binding* binding = lookup(expr.address->name);
      if (binding == nullptr) {
        throw std::runtime_error("unknown MIR load address: " + expr.address->name);
      }
      if (binding->storage == BindingStorage::ScalarSsa && expr.address->indices.empty()) {
        return readVariable(binding->variable, llvmScalarType(binding->type.scalar), *current_,
                            expr.loc);
      }
      AddressResult address = lowerAddress(*expr.address);
      std::string type = llvmScalarType(expr.type.scalar);
      CfgValue result =
          emitValue(type, "load", "load " + type + ", ptr " + address.pointer.name, expr.loc);
      lastInstruction().operands = {address.pointer};
      return result;
    }
    case MirExprKind::Unary: {
      CfgValue operand = lowerExpr(*expr.operands.front());
      if (expr.op == "+") return castTo(std::move(operand), llvmScalarType(expr.type.scalar), expr.loc);
      if (expr.op == "!") {
        CfgValue boolean = toBoolean(std::move(operand), expr.loc);
        CfgValue inverted =
            emitValue("i1", "xor", "xor i1 " + boolean.name + ", true", expr.loc);
        lastInstruction().operands = {boolean, {"i1", "1"}};
        return castTo(std::move(inverted), "i32", expr.loc);
      }
      if (operand.type == "float") {
        CfgValue result = emitValue("float", "fneg", "fneg float " + operand.name, expr.loc);
        lastInstruction().operands = {operand};
        return result;
      }
      CfgValue result = emitValue("i32", "sub", "sub i32 0, " + operand.name, expr.loc);
      lastInstruction().operands = {{"i32", "0"}, operand};
      return result;
    }
    case MirExprKind::Binary: {
      std::vector<const MirExpr*> leftSpine;
      const MirExpr* cursor = &expr;
      while (cursor->kind == MirExprKind::Binary) {
        leftSpine.push_back(cursor);
        cursor = cursor->operands[0].get();
      }
      CfgValue accumulated = lowerExpr(*cursor);
      for (auto it = leftSpine.rbegin(); it != leftSpine.rend(); ++it) {
        accumulated = lowerBinary(**it, std::move(accumulated));
      }
      return accumulated;
    }
    case MirExprKind::Select: {
      if (expr.operands.size() != 3) throw std::runtime_error("MIR Select expects 3 operands");
      CfgValue condition = toBoolean(lowerExpr(*expr.operands[0]), expr.operands[0]->loc);
      if (isSpeculatableIntegerExpr(*expr.operands[1]) &&
          isSpeculatableIntegerExpr(*expr.operands[2])) {
        CfgValue thenValue = castTo(lowerExpr(*expr.operands[1]), "i32",
                                    expr.operands[1]->loc);
        CfgValue elseValue = castTo(lowerExpr(*expr.operands[2]), "i32",
                                    expr.operands[2]->loc);
        CfgValue result = emitValue(
            "i32", "select",
            "select i1 " + condition.name + ", i32 " + thenValue.name + ", i32 " +
                elseValue.name,
            expr.loc);
        lastInstruction().operands = {condition, thenValue, elseValue};
        return result;
      }
      std::size_t thenBlock = createBlock("select.then");
      std::size_t elseBlock = createBlock("select.else");
      std::size_t mergeBlock = createBlock("select.end");
      emitCondBranch(condition, thenBlock, elseBlock, expr.loc);

      sealBlock(thenBlock);
      current_ = thenBlock;
      CfgValue thenValue = castTo(lowerExpr(*expr.operands[1]), llvmScalarType(expr.type.scalar),
                                  expr.operands[1]->loc);
      std::size_t thenExit = *current_;
      emitBranch(mergeBlock, expr.loc);

      sealBlock(elseBlock);
      current_ = elseBlock;
      CfgValue elseValue = castTo(lowerExpr(*expr.operands[2]), llvmScalarType(expr.type.scalar),
                                  expr.operands[2]->loc);
      std::size_t elseExit = *current_;
      emitBranch(mergeBlock, expr.loc);

      sealBlock(mergeBlock);
      current_ = mergeBlock;
      CfgPhi phi;
      phi.loc = expr.loc;
      phi.result = {llvmScalarType(expr.type.scalar), freshValue()};
      phi.incoming = {{thenValue, thenExit}, {elseValue, elseExit}};
      block(mergeBlock).phis.push_back(std::move(phi));
      return block(mergeBlock).phis.back().result;
    }
    case MirExprKind::WideMulMod: {
      if (expr.operands.size() != 3) {
        throw std::runtime_error("MIR WideMulMod expects 3 operands");
      }
      std::vector<CfgValue> wide;
      for (const MirExprPtr& operandExpr : expr.operands) {
        CfgValue operand = castTo(lowerExpr(*operandExpr), "i32", operandExpr->loc);
        CfgValue extended = emitValue(
            "i64", "sext", "sext i32 " + operand.name + " to i64", operandExpr->loc);
        lastInstruction().operands = {operand};
        wide.push_back(extended);
      }
      CfgValue product = emitValue("i64", "mul",
                                   "mul i64 " + wide[0].name + ", " + wide[1].name, expr.loc);
      lastInstruction().operands = {wide[0], wide[1]};
      CfgValue remainder =
          emitValue("i64", "srem",
                    "srem i64 " + product.name + ", " + wide[2].name, expr.loc);
      lastInstruction().operands = {product, wide[2]};
      CfgValue result = emitValue("i32", "trunc",
                                  "trunc i64 " + remainder.name + " to i32", expr.loc);
      lastInstruction().operands = {remainder};
      return result;
    }
    case MirExprKind::RepeatedDivRemPow2: {
      if (expr.operands.size() != 2) {
        throw std::runtime_error("RepeatedDivRemPow2 expects value and count");
      }
      CfgValue value = castTo(lowerExpr(*expr.operands[0]), "i32", expr.loc);
      CfgValue count = castTo(lowerExpr(*expr.operands[1]), "i32", expr.loc);
      int shift = static_cast<int>(parseInteger(expr.op));
      CfgValue result = emitValue(
          "i32", "repeat_div_rem_pow2",
          "call i32 @__macrohard.repeat.divrem.pow2(i32 " + value.name + ", i32 " +
              count.name + ", i32 " + std::to_string(1U << shift) + ")",
          expr.loc);
      lastInstruction().operands = {value, count};
      lastInstruction().immediate = shift;
      return result;
    }
    case MirExprKind::CountTrailingZeros: {
      if (expr.operands.size() != 1) {
        throw std::runtime_error("CountTrailingZeros expects one operand");
      }
      CfgValue value = castTo(lowerExpr(*expr.operands.front()), "i32", expr.loc);
      CfgValue result = emitValue(
          "i32", "cttz32",
          "call i32 @llvm.cttz.i32(i32 " + value.name + ", i1 false)", expr.loc);
      lastInstruction().operands = {value};
      return result;
    }
    case MirExprKind::Call:
      return lowerCall(expr);
  }
  throw std::runtime_error("unknown MIR expression kind");
}

void FunctionLowerer::initializeArray(const Binding& binding, const MirDecl& decl) {
  owner_.requireMemset();
  emitVoid("memset", "call void @llvm.memset.p0.i64(ptr " + binding.pointer.name +
                         ", i8 0, i64 " + std::to_string(byteSize(decl.type)) + ", i1 false)",
           decl.loc);
  lastInstruction().operands = {binding.pointer};
  lastInstruction().immediate = static_cast<std::int64_t>(byteSize(decl.type));
  std::vector<const MirExpr*> slots = initializerSlots(decl);
  Type elementType = scalarTypeOf(decl.type);
  std::string llvmElement = llvmScalarType(elementType.scalar);
  for (std::size_t flat = 0; flat < slots.size(); ++flat) {
    if (slots[flat] == nullptr) continue;
    CfgValue value = castTo(lowerExpr(*slots[flat]), llvmElement, slots[flat]->loc);
    std::size_t remaining = flat;
    std::vector<CfgValue> indices(decl.type.dims.size());
    for (std::size_t i = decl.type.dims.size(); i-- > 0;) {
      std::size_t dim = static_cast<std::size_t>(decl.type.dims[i]);
      indices[i] = {"i32", std::to_string(remaining % dim)};
      remaining /= dim;
    }
    CfgValue pointer = elementPointer(binding, indices, slots[flat]->loc);
    emitVoid("store", "store " + llvmElement + " " + value.name + ", ptr " + pointer.name,
             slots[flat]->loc);
    lastInstruction().operands = {value, pointer};
  }
}

void FunctionLowerer::lowerLocal(const MirDecl& decl) {
  if (!decl.type.isArray()) {
    CfgValue initial = decl.init && decl.init->expr ? lowerExpr(*decl.init->expr)
                                                   : CfgValue{llvmScalarType(decl.type.scalar), "undef"};
    initial = castTo(std::move(initial), llvmScalarType(decl.type.scalar), decl.loc);
    Binding binding;
    binding.sourceName = decl.name;
    binding.type = decl.type;
    binding.storage = BindingStorage::ScalarSsa;
    binding.variable = nextVariable_++;
    int variable = binding.variable;
    bind(std::move(binding));
    writeVariable(variable, *current_, std::move(initial));
    return;
  }

  Binding binding;
  binding.sourceName = decl.name;
  binding.type = decl.type;
  binding.storage = BindingStorage::ArrayMemory;
  binding.pointer = {"ptr", freshValue()};
  CfgInstruction alloca;
  alloca.loc = decl.loc;
  alloca.result = binding.pointer.name;
  alloca.opcode = "alloca";
  alloca.llvmText = binding.pointer.name + " = alloca " + llvmObjectType(decl.type);
  alloca.resultValue = binding.pointer;
  alloca.objectType = decl.type;
  function_.entryPrologue.push_back(std::move(alloca));
  Binding initializationBinding = binding;
  if (decl.init) initializeArray(initializationBinding, decl);
  bind(std::move(binding));
}

void FunctionLowerer::lowerBlock(const MirStmt& stmt) {
  pushScope();
  for (const auto& child : stmt.statements) {
    if (!current_) break;
    lowerStmt(*child);
  }
  popScope();
}

void FunctionLowerer::lowerIf(const MirStmt& stmt) {
  CfgValue condition = toBoolean(lowerExpr(*stmt.condition), stmt.condition->loc);
  std::size_t thenBlock = createBlock("if.then");
  std::size_t joinBlock = createBlock("if.end");
  std::optional<std::size_t> elseBlock;
  if (stmt.elseStmt) elseBlock = createBlock("if.else");
  emitCondBranch(condition, thenBlock, elseBlock ? *elseBlock : joinBlock, stmt.loc);

  sealBlock(thenBlock);
  current_ = thenBlock;
  lowerStmt(*stmt.thenStmt);
  if (current_) emitBranch(joinBlock, stmt.loc);

  if (elseBlock) {
    sealBlock(*elseBlock);
    current_ = *elseBlock;
    lowerStmt(*stmt.elseStmt);
    if (current_) emitBranch(joinBlock, stmt.loc);
  }

  if (block(joinBlock).predecessors.empty()) {
    sealBlock(joinBlock);
    block(joinBlock).terminator.kind = CfgTerminatorKind::Unreachable;
    current_.reset();
  } else {
    sealBlock(joinBlock);
    current_ = joinBlock;
  }
}

void FunctionLowerer::lowerWhile(const MirStmt& stmt) {
  std::size_t header = createBlock("while.cond");
  std::size_t body = createBlock("while.body");
  std::size_t exit = createBlock("while.end");
  emitBranch(header, stmt.loc);

  current_ = header;
  CfgValue condition = toBoolean(lowerExpr(*stmt.condition), stmt.condition->loc);
  emitCondBranch(condition, body, exit, stmt.loc);

  sealBlock(body);
  current_ = body;
  loops_.push_back({exit, header});
  lowerStmt(*stmt.body);
  loops_.pop_back();
  if (current_) emitBranch(header, stmt.loc);

  sealBlock(header);
  sealBlock(exit);
  current_ = exit;
}

void FunctionLowerer::lowerVectorMulAdd(const MirStmt& stmt) {
  if (!stmt.address || !stmt.sourceAddress || !stmt.coefficientAddress || !stmt.expr) {
    throw std::runtime_error("incomplete vector mul-add MIR statement");
  }
  auto mode = stmt.metadata.find("mode");
  if (mode != stmt.metadata.end() && mode->second == "conditional-dot-row-i32") {
    if (!stmt.condition || !stmt.secondaryExpr || stmt.operands.size() != 2) {
      throw std::runtime_error("incomplete vector conditional-dot-row MIR statement");
    }
    AddressResult destination = lowerAddress(*stmt.address);
    AddressResult maskMatrix = lowerAddress(*stmt.sourceAddress);
    AddressResult productMatrix = lowerAddress(*stmt.coefficientAddress);
    CfgValue maskScalar = lowerExpr(*stmt.condition);
    CfgValue productScalar = lowerExpr(*stmt.secondaryExpr);
    CfgValue columns = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue rows = castTo(lowerExpr(*stmt.operands[0]), "i32", stmt.loc);
    CfgValue stride = castTo(lowerExpr(*stmt.operands[1]), "i32", stmt.loc);
    emitValue(
        "i32", "vector_conditional_dot_row_i32",
        "call i32 @__macrohard.vector.conditional.dot.row.i32(ptr " +
            destination.pointer.name + ", ptr " + maskMatrix.pointer.name +
            ", ptr " + productMatrix.pointer.name + ", ptr " + maskScalar.name +
            ", ptr " + productScalar.name + ", i32 " + rows.name + ", i32 " +
            columns.name + ", i32 " + stride.name + ")",
        stmt.loc);
    lastInstruction().operands = {
        destination.pointer, maskMatrix.pointer, productMatrix.pointer,
        maskScalar, productScalar, rows, columns, stride};
    return;
  }
  if (mode != stmt.metadata.end() && mode->second == "conditional-dot-i32") {
    if (!stmt.condition || stmt.operands.size() != 0) {
      throw std::runtime_error("incomplete vector conditional-dot MIR statement");
    }
    AddressResult maskLhs = lowerAddress(*stmt.address);
    AddressResult maskRhs = lowerAddress(*stmt.sourceAddress);
    AddressResult productLhs = lowerAddress(*stmt.coefficientAddress);
    CfgValue productRhs = lowerExpr(*stmt.condition);
    CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue result = emitValue(
        "i32", "vector_conditional_dot_i32",
        "call i32 @__macrohard.vector.conditional.dot.i32(ptr " +
            maskLhs.pointer.name + ", ptr " + maskRhs.pointer.name + ", ptr " +
            productLhs.pointer.name + ", ptr " + productRhs.name + ", i32 " +
            count.name + ")",
        stmt.loc);
    lastInstruction().operands = {maskLhs.pointer, maskRhs.pointer,
                                  productLhs.pointer, productRhs, count};
    auto reduction = stmt.metadata.find("reduction");
    if (reduction == stmt.metadata.end()) {
      throw std::runtime_error("vector conditional-dot has no reduction");
    }
    const Binding* binding = lookup(reduction->second);
    if (!binding || binding->storage != BindingStorage::ScalarSsa) {
      throw std::runtime_error("vector conditional-dot reduction is not an SSA scalar");
    }
    writeVariable(binding->variable, *current_, std::move(result));
    return;
  }
  if (mode != stmt.metadata.end() && mode->second == "dot-row-i32") {
    if (!stmt.secondaryExpr || stmt.operands.size() != 1) {
      throw std::runtime_error("incomplete vector dot-row MIR statement");
    }
    AddressResult destination = lowerAddress(*stmt.address);
    AddressResult source = lowerAddress(*stmt.sourceAddress);
    AddressResult coefficient = lowerAddress(*stmt.coefficientAddress);
    CfgValue columns = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue rows = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
    CfgValue stride = castTo(lowerExpr(*stmt.operands[0]), "i32", stmt.loc);
    emitValue("i32", "vector_dot_row_i32",
              "call i32 @__macrohard.vector.dot.row.i32(ptr " +
                  destination.pointer.name + ", ptr " + source.pointer.name +
                  ", ptr " + coefficient.pointer.name + ", i32 " + rows.name +
                  ", i32 " + columns.name + ", i32 " + stride.name + ")",
              stmt.loc);
    lastInstruction().operands = {destination.pointer, source.pointer,
                                  coefficient.pointer, rows, columns, stride};
    return;
  }
  AddressResult destination = lowerAddress(*stmt.address);
  AddressResult source = lowerAddress(*stmt.sourceAddress);
  AddressResult coefficient = lowerAddress(*stmt.coefficientAddress);
  CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
  CfgValue result = emitValue(
      "i32", "vector_muladd_i32",
      "call i32 @__macrohard.vector.muladd.i32(ptr " + destination.pointer.name +
          ", ptr " + source.pointer.name + ", ptr " + coefficient.pointer.name +
          ", i32 " + count.name + ")",
      stmt.loc);
  lastInstruction().operands = {destination.pointer, source.pointer, coefficient.pointer, count};
  auto aliasGuard = stmt.metadata.find("alias_guard");
  if (aliasGuard != stmt.metadata.end()) lastInstruction().symbol = aliasGuard->second;

  auto induction = stmt.metadata.find("induction");
  if (induction == stmt.metadata.end()) return;
  const Binding* binding = lookup(induction->second);
  if (!binding || binding->storage != BindingStorage::ScalarSsa) {
    throw std::runtime_error("vector loop induction is not an SSA scalar");
  }
  writeVariable(binding->variable, *current_, std::move(result));
}

void FunctionLowerer::lowerVectorFill(const MirStmt& stmt) {
  auto mode = stmt.metadata.find("mode");
  if (mode != stmt.metadata.end() && mode->second == "periodic-iota") {
    if (!stmt.address || !stmt.condition || !stmt.secondaryExpr || !stmt.expr) {
      throw std::runtime_error("incomplete periodic iota fill MIR statement");
    }
    AddressResult destination = lowerAddress(*stmt.address);
    CfgValue replacement = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
    CfgValue period = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
    CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue result = emitValue(
        "i32", "vector_iota_fill_i32",
        "call i32 @__macrohard.vector.iota.fill.i32(ptr " + destination.pointer.name +
            ", i32 " + count.name + ", i32 " + replacement.name + ", i32 " +
            period.name + ")",
        stmt.loc);
    lastInstruction().operands = {destination.pointer, count, replacement, period};
    auto induction = stmt.metadata.find("induction");
    if (induction == stmt.metadata.end()) return;
    const Binding* binding = lookup(induction->second);
    if (!binding || binding->storage != BindingStorage::ScalarSsa) {
      throw std::runtime_error("periodic iota fill induction is not an SSA scalar");
    }
    writeVariable(binding->variable, *current_, std::move(result));
    return;
  }
  if (!stmt.address || !stmt.sourceAddress || !stmt.condition || !stmt.secondaryExpr ||
      !stmt.expr) {
    throw std::runtime_error("incomplete vector fill MIR statement");
  }
  AddressResult destination0 = lowerAddress(*stmt.address);
  AddressResult destination1 = lowerAddress(*stmt.sourceAddress);
  CfgValue value0 = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
  CfgValue value1 = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
  CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
  CfgValue result = emitValue(
      "i32", "vector_fill2_i32",
      "call i32 @__macrohard.vector.fill2.i32(ptr " + destination0.pointer.name +
          ", ptr " + destination1.pointer.name + ", i32 " + value0.name + ", i32 " +
          value1.name + ", i32 " + count.name + ")",
      stmt.loc);
  lastInstruction().operands = {destination0.pointer, destination1.pointer, value0, value1,
                                count};
  auto induction = stmt.metadata.find("induction");
  if (induction == stmt.metadata.end()) return;
  const Binding* binding = lookup(induction->second);
  if (!binding || binding->storage != BindingStorage::ScalarSsa) {
    throw std::runtime_error("vector fill induction is not an SSA scalar");
  }
  writeVariable(binding->variable, *current_, std::move(result));
}

void FunctionLowerer::lowerParallelFor(const MirStmt& stmt) {
  auto worker = stmt.metadata.find("worker");
  auto induction = stmt.metadata.find("induction");
  if (worker == stmt.metadata.end() || induction == stmt.metadata.end() || !stmt.expr ||
      !stmt.secondaryExpr || stmt.operands.size() != stmt.captures.size()) {
    throw std::runtime_error("incomplete parallel-for MIR statement");
  }
  CfgValue lower = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
  CfgValue upper = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
  std::vector<CfgValue> operands = {lower, upper};
  std::vector<std::string> captureTypes;
  std::string call = "call i32 @" + worker->second + "(i32 " + lower.name + ", i32 " +
                     upper.name;
  for (std::size_t index = 0; index < stmt.operands.size(); ++index) {
    CfgValue capture = lowerExpr(*stmt.operands[index]);
    std::string type = stmt.captures[index].type.isArray()
                           ? "ptr"
                           : llvmScalarType(stmt.captures[index].type.scalar);
    capture = castTo(std::move(capture), type, stmt.loc);
    operands.push_back(capture);
    captureTypes.push_back(type);
    call += ", " + type + " " + capture.name;
  }
  call += ")";
  CfgValue partial = emitValue("i32", "parallel_for", call, stmt.loc);
  CfgInstruction& parallel = lastInstruction();
  parallel.operands = operands;
  parallel.symbol = worker->second;
  auto minTrip = stmt.metadata.find("parallel_min_trip");
  parallel.immediate = minTrip == stmt.metadata.end() ? 1 : parseInteger(minTrip->second);
  auto reductionOp = stmt.metadata.find("parallel_reduction_op");
  auto reductionModulus = stmt.metadata.find("parallel_reduction_modulus");
  auto strideCapture = stmt.metadata.find("parallel_stride_capture");
  auto cyclicStrideCapture =
      stmt.metadata.find("parallel_cyclic_stride_capture");
  std::int64_t modulus = reductionModulus == stmt.metadata.end()
                             ? 0
                             : parseInteger(reductionModulus->second);
  parallel.llvmText = call;
  CfgValue parallelResult = parallel.resultValue;
  owner_.registerParallelRegion({worker->second, worker->second, captureTypes,
                                 reductionOp == stmt.metadata.end() ? "" : reductionOp->second,
                                 modulus,
                                 parallel.immediate,
                                 strideCapture == stmt.metadata.end()
                                     ? -1
                                     : static_cast<int>(parseInteger(strideCapture->second)),
                                 cyclicStrideCapture == stmt.metadata.end()
                                     ? -1
                                     : static_cast<int>(
                                           parseInteger(cyclicStrideCapture->second))});

  if (stmt.address && stmt.condition && reductionOp != stmt.metadata.end()) {
    CfgValue initial = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
    std::string opcode;
    if (reductionOp->second == "+") opcode = "add";
    if (reductionOp->second == "^") opcode = "xor";
    if (reductionOp->second == "|") opcode = "or";
    if (reductionOp->second == "&") opcode = "and";
    if (reductionOp->second == "mod+") {
      if (modulus <= 0) throw std::runtime_error("invalid modular parallel reduction");
      CfgValue invalid = emitValue("i1", "icmp", "icmp slt i32 " + partial.name + ", 0",
                                   stmt.loc);
      lastInstruction().symbol = "slt";
      lastInstruction().operands = {parallelResult, CfgValue{"i32", "0"}};
      CfgValue sum = emitValue("i32", "add",
                               "add i32 " + initial.name + ", " + partial.name, stmt.loc);
      lastInstruction().operands = {initial, parallelResult};
      CfgValue reduced = emitValue(
          "i32", "srem", "srem i32 " + sum.name + ", " + std::to_string(modulus), stmt.loc);
      lastInstruction().operands = {
          sum, CfgValue{"i32", std::to_string(static_cast<std::int32_t>(modulus))}};
      partial = emitValue("i32", "select",
                          "select i1 " + invalid.name + ", i32 -1, i32 " + reduced.name,
                          stmt.loc);
      lastInstruction().operands = {invalid, CfgValue{"i32", "-1"}, reduced};
    } else {
      if (opcode.empty()) throw std::runtime_error("unsupported parallel reduction");
      partial = emitValue("i32", opcode,
                          opcode + " i32 " + initial.name + ", " + partial.name, stmt.loc);
      lastInstruction().operands = {initial, parallelResult};
    }
    const Binding* reduction = lookup(stmt.address->name);
    if (!reduction || reduction->storage != BindingStorage::ScalarSsa) {
      throw std::runtime_error("parallel reduction target is not an SSA scalar");
    }
    writeVariable(reduction->variable, *current_, partial);
  }

  CfgValue executes = emitValue("i1", "icmp", "icmp slt i32 " + lower.name + ", " + upper.name,
                                stmt.loc);
  lastInstruction().symbol = "slt";
  lastInstruction().operands = {lower, upper};
  CfgValue finalInduction = emitValue(
      "i32", "select",
      "select i1 " + executes.name + ", i32 " + upper.name + ", i32 " + lower.name, stmt.loc);
  lastInstruction().operands = {executes, upper, lower};
  const Binding* binding = lookup(induction->second);
  if (!binding || binding->storage != BindingStorage::ScalarSsa) {
    throw std::runtime_error("parallel loop induction is not an SSA scalar");
  }
  writeVariable(binding->variable, *current_, std::move(finalInduction));
}

void FunctionLowerer::lowerVectorAxpy(const MirStmt& stmt) {
  if (!stmt.address || !stmt.sourceAddress || !stmt.condition || !stmt.expr) {
    throw std::runtime_error("incomplete vector AXPY MIR statement");
  }
  auto mode = stmt.metadata.find("mode");
  if (mode != stmt.metadata.end() && mode->second == "affine-two-source") {
    if (!stmt.coefficientAddress || !stmt.secondaryExpr) {
      throw std::runtime_error("incomplete vector affine MIR statement");
    }
    AddressResult destination = lowerAddress(*stmt.address);
    AddressResult source0 = lowerAddress(*stmt.sourceAddress);
    AddressResult source1 = lowerAddress(*stmt.coefficientAddress);
    CfgValue coefficient0 = castTo(lowerExpr(*stmt.condition), "i32", stmt.loc);
    CfgValue coefficient1 = castTo(lowerExpr(*stmt.secondaryExpr), "i32", stmt.loc);
    CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
    CfgValue result = emitValue(
        "i32", "vector_affine_i32",
        "call i32 @__macrohard.vector.affine.i32(ptr " + destination.pointer.name +
            ", ptr " + source0.pointer.name + ", ptr " + source1.pointer.name +
            ", i32 " + coefficient0.name + ", i32 " + coefficient1.name + ", i32 " +
            count.name + ")",
        stmt.loc);
    lastInstruction().operands = {destination.pointer, source0.pointer, source1.pointer,
                                  coefficient0, coefficient1, count};
    auto induction = stmt.metadata.find("induction");
    if (induction != stmt.metadata.end()) {
      const Binding* binding = lookup(induction->second);
      if (!binding || binding->storage != BindingStorage::ScalarSsa) {
        throw std::runtime_error("vector affine induction is not an SSA scalar");
      }
      writeVariable(binding->variable, *current_, std::move(result));
    }
    return;
  }
  const bool floating = stmt.metadata.at("element_type") == "f32";
  const std::string scalarType = floating ? "float" : "i32";
  AddressResult destination = lowerAddress(*stmt.address);
  AddressResult source = lowerAddress(*stmt.sourceAddress);
  CfgValue coefficient = castTo(lowerExpr(*stmt.condition), scalarType, stmt.loc);
  CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
  std::string opcode = floating ? "vector_axpy_f32" : "vector_axpy_i32";
  CfgValue result = emitValue(
      "i32", opcode,
      "call i32 @__macrohard.vector.axpy." + std::string(floating ? "f32" : "i32") +
          "(ptr " + destination.pointer.name + ", ptr " + source.pointer.name + ", " +
          scalarType + " " + coefficient.name + ", i32 " + count.name + ")",
      stmt.loc);
  lastInstruction().operands = {destination.pointer, source.pointer, coefficient, count};
  lastInstruction().symbol = stmt.metadata.at("operation");
  auto induction = stmt.metadata.find("induction");
  if (induction == stmt.metadata.end()) return;
  const Binding* binding = lookup(induction->second);
  if (!binding || binding->storage != BindingStorage::ScalarSsa) {
    throw std::runtime_error("vector AXPY induction is not an SSA scalar");
  }
  writeVariable(binding->variable, *current_, std::move(result));
}

void FunctionLowerer::lowerVectorDivAdd(const MirStmt& stmt) {
  if (!stmt.address || !stmt.condition || !stmt.secondaryExpr || !stmt.expr) {
    throw std::runtime_error("incomplete vector div-add MIR statement");
  }
  AddressResult destination = lowerAddress(*stmt.address);
  CfgValue divisor = castTo(lowerExpr(*stmt.condition), "float", stmt.loc);
  CfgValue addend = castTo(lowerExpr(*stmt.secondaryExpr), "float", stmt.loc);
  CfgValue count = castTo(lowerExpr(*stmt.expr), "i32", stmt.loc);
  CfgValue result = emitValue(
      "i32", "vector_divadd_f32",
      "call i32 @__macrohard.vector.divadd.f32(ptr " + destination.pointer.name +
          ", float " + divisor.name + ", float " + addend.name + ", i32 " + count.name +
          ")",
      stmt.loc);
  lastInstruction().operands = {destination.pointer, divisor, addend, count};
  auto induction = stmt.metadata.find("induction");
  if (induction == stmt.metadata.end()) return;
  const Binding* binding = lookup(induction->second);
  if (!binding || binding->storage != BindingStorage::ScalarSsa) {
    throw std::runtime_error("vector div-add induction is not an SSA scalar");
  }
  writeVariable(binding->variable, *current_, std::move(result));
}

void FunctionLowerer::lowerStmt(const MirStmt& stmt) {
  switch (stmt.kind) {
    case MirStmtKind::Nop:
      return;
    case MirStmtKind::Local:
      lowerLocal(stmt.local);
      return;
    case MirStmtKind::Store: {
      if (!stmt.address || !stmt.expr) return;
      const Binding* binding = lookup(stmt.address->name);
      if (binding == nullptr) throw std::runtime_error("unknown MIR store address");
      CfgValue value = castTo(lowerExpr(*stmt.expr), llvmScalarType(stmt.address->type.scalar),
                              stmt.expr->loc);
      if (binding->storage == BindingStorage::ScalarSsa && stmt.address->indices.empty()) {
        writeVariable(binding->variable, *current_, std::move(value));
      } else {
        AddressResult address = lowerAddress(*stmt.address);
        emitVoid("store", "store " + value.type + " " + value.name + ", ptr " +
                              address.pointer.name,
                 stmt.loc);
        lastInstruction().operands = {value, address.pointer};
      }
      return;
    }
    case MirStmtKind::Eval:
      if (stmt.expr) lowerExpr(*stmt.expr);
      return;
    case MirStmtKind::VectorMulAdd:
      lowerVectorMulAdd(stmt);
      return;
    case MirStmtKind::VectorFill:
      lowerVectorFill(stmt);
      return;
    case MirStmtKind::VectorAxpy:
      lowerVectorAxpy(stmt);
      return;
    case MirStmtKind::VectorDivAdd:
      lowerVectorDivAdd(stmt);
      return;
    case MirStmtKind::ParallelFor:
      lowerParallelFor(stmt);
      return;
    case MirStmtKind::If:
      lowerIf(stmt);
      return;
    case MirStmtKind::While:
      lowerWhile(stmt);
      return;
    case MirStmtKind::Break:
      emitBranch(loops_.back().breakTarget, stmt.loc);
      return;
    case MirStmtKind::Continue:
      emitBranch(loops_.back().continueTarget, stmt.loc);
      return;
    case MirStmtKind::Return: {
      CfgValue value;
      if (stmt.expr) {
        value = castTo(lowerExpr(*stmt.expr), function_.returnType, stmt.loc);
      }
      emitReturn(std::move(value), stmt.loc);
      return;
    }
    case MirStmtKind::Block:
      lowerBlock(stmt);
      return;
  }
}

CfgFunction FunctionLowerer::run() {
  std::size_t entry = createBlock("entry");
  current_ = entry;
  sealBlock(entry);
  pushScope();

  for (std::size_t i = 0; i < mir_.params.size(); ++i) {
    const ParameterInfo& param = mir_.params[i];
    CfgValue argument{llvmParameterType(param.type), "%arg" + std::to_string(i)};
    function_.params.push_back({param.name, argument});
    Binding binding;
    binding.sourceName = param.name;
    binding.type = param.type;
    if (param.type.isArray()) {
      binding.storage = BindingStorage::ArrayMemory;
      binding.pointer = argument;
      binding.parameterArray = true;
    } else {
      binding.storage = BindingStorage::ScalarSsa;
      binding.variable = nextVariable_++;
      writeVariable(binding.variable, entry, argument);
    }
    bind(std::move(binding));
  }

  if (mir_.body) lowerStmt(*mir_.body);
  if (current_) {
    if (mir_.returnType.isVoid()) {
      emitReturn({}, mir_.loc);
    } else {
      emitReturn(zeroValue(mir_.returnType), mir_.loc);
    }
  }
  popScope();
  return std::move(function_);
}

std::string blockName(const CfgFunction& function, std::size_t id) {
  return function.blocks.at(id)->name;
}

void addLocation(pugi::xml_node node, SourceLocation loc) {
  node.append_attribute("line").set_value(loc.line);
  node.append_attribute("column").set_value(loc.column);
}

}  // namespace

CfgModule lowerStructuredMirToCfg(const MirModule& module) {
  ModuleLowerer lowerer(module);
  CfgModule result = lowerer.run();
  verifyCfg(result);
  return result;
}

std::string formatCfgInstruction(const CfgInstruction& instruction) {
  std::ostringstream out;
  if (instruction.resultValue.valid()) out << instruction.resultValue.name << " = ";
  if (instruction.opcode == "alloca") {
    out << "alloca " << llvmObjectType(instruction.objectType);
  } else if (instruction.opcode == "load") {
    out << "load " << instruction.resultValue.type << ", ptr "
        << instruction.operands.at(0).name;
  } else if (instruction.opcode == "store") {
    out << "store " << instruction.operands.at(0).type << ' '
        << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name;
  } else if (instruction.opcode == "getelementptr") {
    out << "getelementptr inbounds " << llvmObjectType(instruction.objectType) << ", ptr "
        << instruction.operands.at(0).name;
    if (!instruction.flag) out << ", i32 0";
    for (std::size_t i = 1; i < instruction.operands.size(); ++i) {
      out << ", " << instruction.operands[i].type << ' ' << instruction.operands[i].name;
    }
  } else if (instruction.opcode == "call") {
    out << "call " << (instruction.resultValue.valid() ? instruction.resultValue.type : "void")
        << " @" << instruction.symbol << '(';
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
      if (i != 0) out << ", ";
      out << instruction.operands[i].type << ' ' << instruction.operands[i].name;
    }
    out << ')';
  } else if (instruction.opcode == "memset") {
    out << "call void @llvm.memset.p0.i64(ptr " << instruction.operands.at(0).name
        << ", i8 0, i64 " << instruction.immediate << ", i1 false)";
  } else if (instruction.opcode == "vector_muladd_i32") {
    out << "call i32 @__macrohard.vector.muladd.i32(ptr "
        << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
        << ", ptr " << instruction.operands.at(2).name << ", i32 "
        << instruction.operands.at(3).name << ')';
  } else if (instruction.opcode == "vector_conditional_dot_i32") {
    out << "call i32 @__macrohard.vector.conditional.dot.i32(ptr "
        << instruction.operands.at(0).name << ", ptr "
        << instruction.operands.at(1).name << ", ptr "
        << instruction.operands.at(2).name << ", ptr "
        << instruction.operands.at(3).name << ", i32 "
        << instruction.operands.at(4).name << ')';
  } else if (instruction.opcode == "vector_conditional_dot_row_i32") {
    out << "call i32 @__macrohard.vector.conditional.dot.row.i32(ptr "
        << instruction.operands.at(0).name << ", ptr "
        << instruction.operands.at(1).name << ", ptr "
        << instruction.operands.at(2).name << ", ptr "
        << instruction.operands.at(3).name << ", ptr "
        << instruction.operands.at(4).name << ", i32 "
        << instruction.operands.at(5).name << ", i32 "
        << instruction.operands.at(6).name << ", i32 "
        << instruction.operands.at(7).name << ')';
  } else if (instruction.opcode == "vector_dot_row_i32") {
    out << "call i32 @__macrohard.vector.dot.row.i32(ptr "
        << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
        << ", ptr " << instruction.operands.at(2).name << ", i32 "
        << instruction.operands.at(3).name << ", i32 "
        << instruction.operands.at(4).name << ", i32 "
        << instruction.operands.at(5).name << ')';
  } else if (instruction.opcode == "vector_fill2_i32") {
    out << "call i32 @__macrohard.vector.fill2.i32(ptr " << instruction.operands.at(0).name
        << ", ptr " << instruction.operands.at(1).name << ", i32 "
        << instruction.operands.at(2).name << ", i32 " << instruction.operands.at(3).name
        << ", i32 " << instruction.operands.at(4).name << ')';
  } else if (instruction.opcode == "vector_iota_fill_i32") {
    out << "call i32 @__macrohard.vector.iota.fill.i32(ptr "
        << instruction.operands.at(0).name << ", i32 " << instruction.operands.at(1).name
        << ", i32 " << instruction.operands.at(2).name << ", i32 "
        << instruction.operands.at(3).name << ')';
  } else if (instruction.opcode == "vector_axpy_i32" ||
             instruction.opcode == "vector_axpy_f32") {
    std::string scalarType = instruction.opcode == "vector_axpy_f32" ? "float" : "i32";
    out << "call i32 @__macrohard.vector.axpy."
        << (instruction.opcode == "vector_axpy_f32" ? "f32" : "i32") << '.'
        << (instruction.symbol == "-" ? "sub" : "add") << "(ptr "
        << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
        << ", " << scalarType << ' ' << instruction.operands.at(2).name << ", i32 "
        << instruction.operands.at(3).name << ')';
  } else if (instruction.opcode == "vector_affine_i32") {
    out << "call i32 @__macrohard.vector.affine.i32(ptr "
        << instruction.operands.at(0).name << ", ptr " << instruction.operands.at(1).name
        << ", ptr " << instruction.operands.at(2).name << ", i32 "
        << instruction.operands.at(3).name << ", i32 " << instruction.operands.at(4).name
        << ", i32 " << instruction.operands.at(5).name << ')';
  } else if (instruction.opcode == "vector_divadd_f32") {
    out << "call i32 @__macrohard.vector.divadd.f32(ptr "
        << instruction.operands.at(0).name << ", float " << instruction.operands.at(1).name
        << ", float " << instruction.operands.at(2).name << ", i32 "
        << instruction.operands.at(3).name << ')';
  } else if (instruction.opcode == "repeat_div_rem_pow2") {
    out << "call i32 @__macrohard.repeat.divrem.pow2(i32 "
        << instruction.operands.at(0).name << ", i32 " << instruction.operands.at(1).name
        << ", i32 " << (1U << instruction.immediate) << ')';
  } else if (instruction.opcode == "cttz32") {
    out << "call i32 @llvm.cttz.i32(i32 " << instruction.operands.at(0).name
        << ", i1 false)";
  } else if (instruction.opcode == "parallel_for") {
    out << "call i32 @" << instruction.symbol << '(';
    for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
      if (index != 0) out << ", ";
      out << instruction.operands[index].type << ' ' << instruction.operands[index].name;
    }
    out << ')';
  } else if (instruction.opcode == "sitofp") {
    out << "sitofp i32 " << instruction.operands.at(0).name << " to float";
  } else if (instruction.opcode == "fptosi") {
    out << "fptosi float " << instruction.operands.at(0).name << " to i32";
  } else if (instruction.opcode == "zext") {
    out << "zext i1 " << instruction.operands.at(0).name << " to i32";
  } else if (instruction.opcode == "fpext") {
    out << "fpext float " << instruction.operands.at(0).name << " to double";
  } else if (instruction.opcode == "sext") {
    out << "sext i32 " << instruction.operands.at(0).name << " to i64";
  } else if (instruction.opcode == "prepare_sdiv_abs") {
    out << "sext i32 " << instruction.operands.at(0).name << " to i64";
  } else if (instruction.opcode == "prepare_sdiv_reciprocal") {
    out << "add i64 " << instruction.operands.at(0).name << ", 0";
  } else if (instruction.opcode == "fast_sdiv_invariant") {
    out << "sdiv i32 " << instruction.operands.at(0).name << ", "
        << instruction.operands.at(1).name;
  } else if (instruction.opcode == "trunc") {
    out << "trunc i64 " << instruction.operands.at(0).name << " to i32";
  } else if (instruction.opcode == "icmp" || instruction.opcode == "fcmp") {
    out << instruction.opcode << ' ' << instruction.symbol << ' '
        << instruction.operands.at(0).type << ' ' << instruction.operands.at(0).name << ", "
        << instruction.operands.at(1).name;
  } else if (instruction.opcode == "fneg") {
    out << "fneg float " << instruction.operands.at(0).name;
  } else if (instruction.opcode == "select") {
    out << "select i1 " << instruction.operands.at(0).name << ", "
        << instruction.resultValue.type << ' ' << instruction.operands.at(1).name << ", "
        << instruction.resultValue.type << ' ' << instruction.operands.at(2).name;
  } else if (instruction.opcode == "shl") {
    out << "shl i32 " << instruction.operands.at(0).name << ", "
        << instruction.operands.at(1).name;
  } else if (instruction.operands.size() == 2) {
    out << instruction.opcode << ' ' << instruction.resultValue.type << ' '
        << instruction.operands.at(0).name << ", " << instruction.operands.at(1).name;
  } else {
    return instruction.llvmText;
  }
  return out.str();
}

void verifyCfg(const CfgModule& module) {
  for (const CfgFunction& function : module.functions) {
    if (function.blocks.empty()) {
      throw std::runtime_error("CFG function `" + function.name + "` has no entry block");
    }
    for (std::size_t i = 0; i < function.blocks.size(); ++i) {
      const CfgBlock& block = *function.blocks[i];
      if (block.id != i) throw std::runtime_error("CFG block id is inconsistent");
      if (!block.sealed) {
        throw std::runtime_error("CFG block `" + block.name + "` was not sealed");
      }
      if (block.terminator.kind == CfgTerminatorKind::None) {
        throw std::runtime_error("CFG block `" + block.name + "` has no terminator");
      }
      for (std::size_t successor : block.successors) {
        const auto& predecessors = function.blocks.at(successor)->predecessors;
        if (std::find(predecessors.begin(), predecessors.end(), i) == predecessors.end()) {
          throw std::runtime_error("CFG predecessor/successor relation is inconsistent");
        }
      }
      for (const CfgPhi& phi : block.phis) {
        if (phi.incoming.size() != block.predecessors.size()) {
          throw std::runtime_error("phi `" + phi.result.name + "` in block `" + block.name +
                                   "` does not cover every predecessor");
        }
      }
    }
  }
}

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
          node.append_attribute("opcode").set_value(instruction.opcode.c_str());
          node.append_attribute("result").set_value(instruction.result.c_str());
          std::string text = formatCfgInstruction(instruction);
          node.text().set(text.c_str());
          addLocation(node, instruction.loc);
        }
      }
      for (const CfgInstruction& instruction : block.instructions) {
        pugi::xml_node node = blockNode.append_child("Instruction");
        node.append_attribute("opcode").set_value(instruction.opcode.c_str());
        node.append_attribute("result").set_value(instruction.result.c_str());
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

void writeLlvmIr(std::ostream& out, const CfgModule& module) {
  out << "; Generated by MacrohardCompiler\n";
  out << "source_filename = \"" << escapeLlvmString(module.sourcePath) << "\"\n\n";
  for (const std::string& global : module.globalDefinitions) out << global << '\n';
  for (const std::string& string : module.stringDefinitions) out << string << '\n';
  if (!module.globalDefinitions.empty() || !module.stringDefinitions.empty()) out << '\n';
  for (const std::string& declaration : module.declarations) out << declaration << '\n';
  if (!module.declarations.empty()) out << '\n';

  bool usesVectorMulAdd = false;
  bool usesVectorConditionalDot = false;
  bool usesVectorConditionalDotRow = false;
  bool usesVectorDotRow = false;
  bool usesVectorFill = false;
  bool usesVectorIotaFill = false;
  bool usesVectorAxpyI32Add = false;
  bool usesVectorAxpyI32Sub = false;
  bool usesVectorAxpyF32Add = false;
  bool usesVectorAxpyF32Sub = false;
  bool usesVectorAffineI32 = false;
  bool usesVectorDivAddF32 = false;
  bool usesRepeatDivRem = false;
  bool usesCttz = false;
  for (const CfgFunction& function : module.functions) {
    for (const auto& block : function.blocks) {
      for (const CfgInstruction& instruction : block->instructions) {
        usesVectorMulAdd |= instruction.opcode == "vector_muladd_i32";
        usesVectorConditionalDot |=
            instruction.opcode == "vector_conditional_dot_i32";
        usesVectorConditionalDotRow |=
            instruction.opcode == "vector_conditional_dot_row_i32";
        usesVectorDotRow |= instruction.opcode == "vector_dot_row_i32";
        usesVectorFill |= instruction.opcode == "vector_fill2_i32";
        usesVectorIotaFill |= instruction.opcode == "vector_iota_fill_i32";
        usesVectorAxpyI32Add |=
            instruction.opcode == "vector_axpy_i32" && instruction.symbol != "-";
        usesVectorAxpyI32Sub |=
            instruction.opcode == "vector_axpy_i32" && instruction.symbol == "-";
        usesVectorAxpyF32Add |=
            instruction.opcode == "vector_axpy_f32" && instruction.symbol != "-";
        usesVectorAxpyF32Sub |=
            instruction.opcode == "vector_axpy_f32" && instruction.symbol == "-";
        usesVectorAffineI32 |= instruction.opcode == "vector_affine_i32";
        usesVectorDivAddF32 |= instruction.opcode == "vector_divadd_f32";
        usesRepeatDivRem |= instruction.opcode == "repeat_div_rem_pow2";
        usesCttz |= instruction.opcode == "cttz32";
      }
    }
  }
  if (usesCttz) {
    out << "declare i32 @llvm.cttz.i32(i32, i1 immarg)\n\n";
  }
  if (usesVectorMulAdd) {
    out << "define internal i32 @__macrohard.vector.muladd.i32(ptr %dst, ptr %src, "
           "ptr %coeff, i32 %count) {\n"
           "entry:\n"
           "  br label %loop\n"
           "loop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\n"
           "body:\n"
           "  %dp = getelementptr inbounds i32, ptr %dst, i32 %i\n"
           "  %sp = getelementptr inbounds i32, ptr %src, i32 %i\n"
           "  %dv = load i32, ptr %dp\n"
           "  %sv = load i32, ptr %sp\n"
           "  %cv = load i32, ptr %coeff\n"
           "  %product = mul i32 %dv, %cv\n"
           "  %value = add i32 %product, %sv\n"
           "  store i32 %value, ptr %dp\n"
           "  %next = add i32 %i, 1\n"
           "  br label %loop\n"
           "exit:\n"
           "  ret i32 %i\n"
           "}\n\n";
  }
  if (usesVectorConditionalDot) {
    out << "define internal i32 @__macrohard.vector.conditional.dot.i32("
           "ptr %mask.lhs, ptr %mask.rhs, ptr %product.lhs, ptr %product.rhs, "
           "i32 %count) {\n"
           "entry:\n"
           "  br label %loop\n"
           "loop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %sum = phi i32 [ 0, %entry ], [ %sum.next, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\n"
           "body:\n"
           "  %mlp = getelementptr inbounds i32, ptr %mask.lhs, i32 %i\n"
           "  %mrp = getelementptr inbounds i32, ptr %mask.rhs, i32 %i\n"
           "  %plp = getelementptr inbounds i32, ptr %product.lhs, i32 %i\n"
           "  %prp = getelementptr inbounds i32, ptr %product.rhs, i32 %i\n"
           "  %ml = load i32, ptr %mlp\n"
           "  %mr = load i32, ptr %mrp\n"
           "  %pl = load i32, ptr %plp\n"
           "  %pr = load i32, ptr %prp\n"
           "  %mask.product = mul i32 %ml, %mr\n"
           "  %remainder = srem i32 %mask.product, 2\n"
           "  %include = icmp eq i32 %remainder, 0\n"
           "  %product = mul i32 %pl, %pr\n"
           "  %selected = select i1 %include, i32 %product, i32 0\n"
           "  %sum.next = add i32 %sum, %selected\n"
           "  %next = add i32 %i, 1\n"
           "  br label %loop\n"
           "exit:\n"
           "  ret i32 %sum\n"
           "}\n\n";
  }
  if (usesVectorConditionalDotRow) {
    out << "define internal i32 @__macrohard.vector.conditional.dot.row.i32("
           "ptr %dst, ptr %mask.matrix, ptr %product.matrix, ptr %mask.scalar, "
           "ptr %product.scalar, i32 %rows, i32 %columns, i32 %stride) {\n"
           "entry:\n"
           "  br label %column.loop\n"
           "column.loop:\n"
           "  %column = phi i32 [ 0, %entry ], [ %column.next, %column.exit ]\n"
           "  %column.cond = icmp slt i32 %column, %columns\n"
           "  br i1 %column.cond, label %row.loop, label %exit\n"
           "row.loop:\n"
           "  %row = phi i32 [ 0, %column.loop ], [ %row.next, %row.body ]\n"
           "  %sum = phi i32 [ 0, %column.loop ], [ %sum.next, %row.body ]\n"
           "  %row.cond = icmp slt i32 %row, %rows\n"
           "  br i1 %row.cond, label %row.body, label %column.exit\n"
           "row.body:\n"
           "  %row.offset = mul i32 %row, %stride\n"
           "  %matrix.index = add i32 %row.offset, %column\n"
           "  %mask.matrix.ptr = getelementptr i32, ptr %mask.matrix, i32 %matrix.index\n"
           "  %product.matrix.ptr = getelementptr i32, ptr %product.matrix, i32 %matrix.index\n"
           "  %mask.scalar.ptr = getelementptr i32, ptr %mask.scalar, i32 %row\n"
           "  %product.scalar.ptr = getelementptr i32, ptr %product.scalar, i32 %row\n"
           "  %mask.matrix.value = load i32, ptr %mask.matrix.ptr\n"
           "  %product.matrix.value = load i32, ptr %product.matrix.ptr\n"
           "  %mask.scalar.value = load i32, ptr %mask.scalar.ptr\n"
           "  %product.scalar.value = load i32, ptr %product.scalar.ptr\n"
           "  %mask.product = mul i32 %mask.matrix.value, %mask.scalar.value\n"
           "  %remainder = srem i32 %mask.product, 2\n"
           "  %include = icmp eq i32 %remainder, 0\n"
           "  %product = mul i32 %product.matrix.value, %product.scalar.value\n"
           "  %selected = select i1 %include, i32 %product, i32 0\n"
           "  %sum.next = add i32 %sum, %selected\n"
           "  %row.next = add i32 %row, 1\n"
           "  br label %row.loop\n"
           "column.exit:\n"
           "  %dst.ptr = getelementptr i32, ptr %dst, i32 %column\n"
           "  store i32 %sum, ptr %dst.ptr\n"
           "  %column.next = add i32 %column, 1\n"
           "  br label %column.loop\n"
           "exit:\n"
           "  ret i32 %column\n"
           "}\n\n";
  }
  if (usesVectorDotRow) {
    out << "define internal i32 @__macrohard.vector.dot.row.i32(ptr %dst, ptr %src, "
           "ptr %coeff, i32 %rows, i32 %columns, i32 %stride) {\n"
           "entry:\n"
           "  br label %column.loop\n"
           "column.loop:\n"
           "  %column = phi i32 [ 0, %entry ], [ %column.next, %column.exit ]\n"
           "  %column.cond = icmp slt i32 %column, %columns\n"
           "  br i1 %column.cond, label %row.loop, label %exit\n"
           "row.loop:\n"
           "  %row = phi i32 [ 0, %column.loop ], [ %row.next, %row.body ]\n"
           "  %sum = phi i32 [ 0, %column.loop ], [ %sum.next, %row.body ]\n"
           "  %row.cond = icmp slt i32 %row, %rows\n"
           "  br i1 %row.cond, label %row.body, label %column.exit\n"
           "row.body:\n"
           "  %row.offset = mul i32 %row, %stride\n"
           "  %source.index = add i32 %row.offset, %column\n"
           "  %source.ptr = getelementptr i32, ptr %src, i32 %source.index\n"
           "  %coefficient.ptr = getelementptr i32, ptr %coeff, i32 %row\n"
           "  %source.value = load i32, ptr %source.ptr\n"
           "  %coefficient.value = load i32, ptr %coefficient.ptr\n"
           "  %product = mul i32 %source.value, %coefficient.value\n"
           "  %sum.next = add i32 %sum, %product\n"
           "  %row.next = add i32 %row, 1\n"
           "  br label %row.loop\n"
           "column.exit:\n"
           "  %destination.ptr = getelementptr i32, ptr %dst, i32 %column\n"
           "  store i32 %sum, ptr %destination.ptr\n"
           "  %column.next = add i32 %column, 1\n"
           "  br label %column.loop\n"
           "exit:\n"
           "  ret i32 %column\n"
           "}\n\n";
  }
  if (usesVectorFill) {
    out << "define internal i32 @__macrohard.vector.fill2.i32(ptr %dst0, ptr %dst1, "
           "i32 %value0, i32 %value1, i32 %count) {\n"
           "entry:\n"
           "  br label %loop\n"
           "loop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\n"
           "body:\n"
           "  %p0 = getelementptr inbounds i32, ptr %dst0, i32 %i\n"
           "  %p1 = getelementptr inbounds i32, ptr %dst1, i32 %i\n"
           "  store i32 %value0, ptr %p0\n"
           "  store i32 %value1, ptr %p1\n"
           "  %next = add i32 %i, 1\n"
           "  br label %loop\n"
           "exit:\n"
           "  ret i32 %i\n"
           "}\n\n";
  }
  if (usesVectorIotaFill) {
    out << "define internal i32 @__macrohard.vector.iota.fill.i32(ptr %dst, i32 %count, "
           "i32 %replacement, i32 %period) {\n"
           "entry:\n"
           "  br label %loop\n"
           "loop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\n"
           "body:\n"
           "  %rem = srem i32 %i, %period\n"
           "  %replace = icmp eq i32 %rem, 0\n"
           "  %value = select i1 %replace, i32 %replacement, i32 %i\n"
           "  %p = getelementptr inbounds i32, ptr %dst, i32 %i\n"
           "  store i32 %value, ptr %p\n"
           "  %next = add i32 %i, 1\n"
           "  br label %loop\n"
           "exit:\n"
           "  ret i32 %i\n"
           "}\n\n";
  }
  auto writeAxpy = [&](const char* type, const char* suffix, const char* op) {
    out << "define internal i32 @__macrohard.vector.axpy." << suffix << '.'
        << (std::string(op) == "sub" ? "sub" : "add")
        << "(ptr %dst, ptr %src, " << type << " %coefficient, i32 %count) {\n"
           "entry:\n  br label %loop\nloop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\nbody:\n"
           "  %dp = getelementptr inbounds "
        << type << ", ptr %dst, i32 %i\n  %sp = getelementptr inbounds " << type
        << ", ptr %src, i32 %i\n  %dv = load " << type
        << ", ptr %dp\n  %sv = load " << type << ", ptr %sp\n  %product = "
        << (std::string(type) == "float" ? "fmul" : "mul") << ' ' << type
        << " %sv, %coefficient\n  %value = "
        << (std::string(type) == "float"
                ? (std::string(op) == "sub" ? "fsub" : "fadd")
                : (std::string(op) == "sub" ? "sub" : "add"))
        << ' ' << type
        << " %dv, %product\n  store " << type
        << " %value, ptr %dp\n  %next = add i32 %i, 1\n  br label %loop\n"
           "exit:\n  ret i32 %i\n}\n\n";
  };
  if (usesVectorAxpyI32Add) writeAxpy("i32", "i32", "add");
  if (usesVectorAxpyI32Sub) writeAxpy("i32", "i32", "sub");
  if (usesVectorAxpyF32Add) writeAxpy("float", "f32", "add");
  if (usesVectorAxpyF32Sub) writeAxpy("float", "f32", "sub");
  if (usesVectorAffineI32) {
    out << "define internal i32 @__macrohard.vector.affine.i32("
           "ptr %dst, ptr %src0, ptr %src1, i32 %coefficient0, i32 %coefficient1, "
           "i32 %count) {\nentry:\n  br label %loop\nloop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\nbody:\n"
           "  %dp = getelementptr inbounds i32, ptr %dst, i32 %i\n"
           "  %s0p = getelementptr inbounds i32, ptr %src0, i32 %i\n"
           "  %s1p = getelementptr inbounds i32, ptr %src1, i32 %i\n"
           "  %s0 = load i32, ptr %s0p\n"
           "  %s1 = load i32, ptr %s1p\n"
           "  %p0 = mul i32 %s0, %coefficient0\n"
           "  %p1 = mul i32 %s1, %coefficient1\n"
           "  %value = add i32 %p0, %p1\n"
           "  store i32 %value, ptr %dp\n"
           "  %next = add i32 %i, 1\n  br label %loop\n"
           "exit:\n  ret i32 %i\n}\n\n";
  }
  if (usesVectorDivAddF32) {
    out << "define internal i32 @__macrohard.vector.divadd.f32(ptr %dst, float %divisor, "
           "float %addend, i32 %count) {\nentry:\n  br label %loop\nloop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\nbody:\n"
           "  %dp = getelementptr inbounds float, ptr %dst, i32 %i\n"
           "  %dv = load float, ptr %dp\n"
           "  %quotient = fdiv float %dv, %divisor\n"
           "  %value = fadd float %quotient, %addend\n"
           "  store float %value, ptr %dp\n"
           "  %next = add i32 %i, 1\n  br label %loop\n"
           "exit:\n  ret i32 %i\n}\n\n";
  }
  if (usesRepeatDivRem) {
    out << "define internal i32 @__macrohard.repeat.divrem.pow2(i32 %value, i32 %count, "
           "i32 %divisor) {\n"
           "entry:\n"
           "  br label %loop\n"
           "loop:\n"
           "  %i = phi i32 [ 0, %entry ], [ %next, %body ]\n"
           "  %current = phi i32 [ %value, %entry ], [ %quotient, %body ]\n"
           "  %cond = icmp slt i32 %i, %count\n"
           "  br i1 %cond, label %body, label %exit\n"
           "body:\n"
           "  %quotient = sdiv i32 %current, %divisor\n"
           "  %next = add i32 %i, 1\n"
           "  br label %loop\n"
           "exit:\n"
           "  %result = srem i32 %current, %divisor\n"
           "  ret i32 %result\n"
           "}\n\n";
  }

  for (const CfgFunction& function : module.functions) {
    out << "define " << function.returnType << " @" << function.name << '(';
    for (std::size_t i = 0; i < function.params.size(); ++i) {
      if (i != 0) out << ", ";
      out << function.params[i].value.type << ' ' << function.params[i].value.name;
    }
    out << ") {\n";
    for (const auto& blockPtr : function.blocks) {
      const CfgBlock& block = *blockPtr;
      out << block.name << ":\n";
      for (const CfgPhi& phi : block.phis) {
        out << "  " << phi.result.name << " = phi " << phi.result.type << ' ';
        for (std::size_t i = 0; i < phi.incoming.size(); ++i) {
          if (i != 0) out << ", ";
          out << "[ " << phi.incoming[i].value.name << ", %"
              << blockName(function, phi.incoming[i].predecessor) << " ]";
        }
        out << '\n';
      }
      if (block.id == 0) {
        for (const CfgInstruction& instruction : function.entryPrologue)
          out << "  " << formatCfgInstruction(instruction) << '\n';
      }
      for (const CfgInstruction& instruction : block.instructions)
        out << "  " << formatCfgInstruction(instruction) << '\n';

      const CfgTerminator& term = block.terminator;
      switch (term.kind) {
        case CfgTerminatorKind::Branch:
          out << "  br label %" << blockName(function, term.target) << '\n';
          break;
        case CfgTerminatorKind::CondBranch:
          out << "  br i1 " << term.condition.name << ", label %"
              << blockName(function, term.trueTarget) << ", label %"
              << blockName(function, term.falseTarget) << '\n';
          break;
        case CfgTerminatorKind::Return:
          if (term.returnValue.valid())
            out << "  ret " << term.returnValue.type << ' ' << term.returnValue.name << '\n';
          else
            out << "  ret void\n";
          break;
        case CfgTerminatorKind::Unreachable:
          out << "  unreachable\n";
          break;
        case CfgTerminatorKind::None:
          throw std::runtime_error("cannot write unterminated CFG block");
      }
    }
    out << "}\n\n";
  }
}

}  // namespace mc

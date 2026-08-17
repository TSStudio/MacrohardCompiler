#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "cfg_ir.h"
#include "cfg_lowering_utils.h"
#include "finals_vector_syntax.h"
#include "machine_ir.h"
#include "type.h"

namespace {

using mc::CfgBlock;
using mc::CfgFunction;
using mc::CfgInstruction;
using mc::CfgModule;
using mc::CfgParameter;
using mc::CfgPhi;
using mc::CfgPhiIncoming;
using mc::CfgTerminatorKind;
using mc::CfgValue;

constexpr const char* kI32x4 = "<4 x i32>";
constexpr const char* kI32x2 = "<2 x i32>";
constexpr const char* kF32x4 = "<4 x float>";

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "fixed-vector backend test failed: " << message << '\n';
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) fail(message);
}

std::unique_ptr<CfgBlock> block(std::size_t id, std::string name) {
    auto result = std::make_unique<CfgBlock>();
    result->id = id;
    result->name = std::move(name);
    result->sealed = true;
    return result;
}

CfgInstruction binary(std::string opcode, CfgValue result, CfgValue lhs,
                      CfgValue rhs) {
    CfgInstruction instruction;
    instruction.opcode = std::move(opcode);
    instruction.result = result.name;
    instruction.resultValue = std::move(result);
    instruction.operands = {std::move(lhs), std::move(rhs)};
    return instruction;
}

CfgFunction vectorAddFunction() {
    CfgFunction function;
    function.name = "vector_add_i32";
    function.returnType = kI32x4;
    function.params = {{"a", {kI32x4, "%arg0"}},
                       {"b", {kI32x4, "%arg1"}}};
    auto entry = block(0, "entry");
    entry->instructions.push_back(binary(
        "add", {kI32x4, "%sum"}, {kI32x4, "%arg0"}, {kI32x4, "%arg1"}));
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kI32x4, "%sum"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorAdd64Function() {
    CfgFunction function;
    function.name = "vector_add_i32x2";
    function.returnType = kI32x2;
    function.params = {{"a", {kI32x2, "%arg0"}},
                       {"b", {kI32x2, "%arg1"}}};
    auto entry = block(0, "entry");
    entry->instructions.push_back(binary(
        "add", {kI32x2, "%sum"}, {kI32x2, "%arg0"}, {kI32x2, "%arg1"}));
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kI32x2, "%sum"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorFloatFunction() {
    CfgFunction function;
    function.name = "vector_add_f32";
    function.returnType = kF32x4;
    function.params = {{"a", {kF32x4, "%arg0"}},
                       {"b", {kF32x4, "%arg1"}}};
    auto entry = block(0, "entry");
    entry->instructions.push_back(binary(
        "fadd", {kF32x4, "%sum"}, {kF32x4, "%arg0"}, {kF32x4, "%arg1"}));
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kF32x4, "%sum"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorMemoryFunction() {
    CfgFunction function;
    function.name = "vector_memory";
    function.returnType = kI32x4;
    function.params = {{"pointer", {"ptr", "%arg0"}},
                       {"value", {kI32x4, "%arg1"}}};
    auto entry = block(0, "entry");
    CfgInstruction store;
    store.opcode = "store";
    store.operands = {{kI32x4, "%arg1"}, {"ptr", "%arg0"}};
    entry->instructions.push_back(std::move(store));
    CfgInstruction load;
    load.opcode = "load";
    load.result = "%loaded";
    load.resultValue = {kI32x4, "%loaded"};
    load.operands = {{"ptr", "%arg0"}};
    entry->instructions.push_back(std::move(load));
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kI32x4, "%loaded"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorArrayFunction() {
    CfgFunction function;
    function.name = "vector_array";
    function.returnType = kI32x4;
    function.params = {{"index", {"i32", "%arg0"}}};

    mc::Type arrayType = mc::Type::fixedVector(mc::ScalarKind::Int, 4);
    arrayType.dims = {8};
    CfgInstruction alloca;
    alloca.opcode = "alloca";
    alloca.result = "%array";
    alloca.resultValue = {"ptr", "%array"};
    alloca.objectType = arrayType;
    function.entryPrologue.push_back(std::move(alloca));

    auto entry = block(0, "entry");
    CfgInstruction gep;
    gep.opcode = "getelementptr";
    gep.result = "%element";
    gep.resultValue = {"ptr", "%element"};
    gep.operands = {{"ptr", "%array"}, {"i32", "%arg0"}};
    gep.objectType = arrayType;
    entry->instructions.push_back(std::move(gep));

    CfgInstruction load;
    load.opcode = "load";
    load.result = "%loaded";
    load.resultValue = {kI32x4, "%loaded"};
    load.operands = {{"ptr", "%element"}};
    entry->instructions.push_back(std::move(load));
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kI32x4, "%loaded"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorPhiFunction() {
    CfgFunction function;
    function.name = "vector_phi";
    function.returnType = kI32x4;
    function.params = {{"condition", {"i32", "%arg0"}},
                       {"a", {kI32x4, "%arg1"}},
                       {"b", {kI32x4, "%arg2"}}};

    auto entry = block(0, "entry");
    entry->successors = {1, 2};
    entry->terminator.kind = CfgTerminatorKind::CondBranch;
    entry->terminator.condition = {"i32", "%arg0"};
    entry->terminator.trueTarget = 1;
    entry->terminator.falseTarget = 2;

    auto left = block(1, "left");
    left->predecessors = {0};
    left->successors = {3};
    left->terminator.kind = CfgTerminatorKind::Branch;
    left->terminator.target = 3;

    auto right = block(2, "right");
    right->predecessors = {0};
    right->successors = {3};
    right->terminator.kind = CfgTerminatorKind::Branch;
    right->terminator.target = 3;

    auto merge = block(3, "merge");
    merge->predecessors = {1, 2};
    CfgPhi phi;
    phi.result = {kI32x4, "%selected"};
    phi.incoming = {{{kI32x4, "%arg1"}, 1}, {{kI32x4, "%arg2"}, 2}};
    merge->phis.push_back(std::move(phi));
    merge->terminator.kind = CfgTerminatorKind::Return;
    merge->terminator.returnValue = {kI32x4, "%selected"};

    function.blocks.push_back(std::move(entry));
    function.blocks.push_back(std::move(left));
    function.blocks.push_back(std::move(right));
    function.blocks.push_back(std::move(merge));
    return function;
}

CfgFunction vectorIdentityFunction() {
    CfgFunction function;
    function.name = "vector_identity";
    function.returnType = kI32x4;
    function.params = {{"value", {kI32x4, "%arg0"}}};
    auto entry = block(0, "entry");
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kI32x4, "%arg0"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorCallerFunction() {
    CfgFunction function;
    function.name = "vector_caller";
    function.returnType = kI32x4;
    function.params = {{"value", {kI32x4, "%arg0"}}};
    auto entry = block(0, "entry");
    CfgInstruction call;
    call.opcode = "call";
    call.symbol = "vector_identity";
    call.result = "%result";
    call.resultValue = {kI32x4, "%result"};
    call.operands = {{kI32x4, "%arg0"}};
    entry->instructions.push_back(std::move(call));
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kI32x4, "%result"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorLiveAcrossCallFunction() {
    CfgFunction function;
    function.name = "vector_live_across_call";
    function.returnType = kI32x4;
    function.params = {{"live", {kI32x4, "%arg0"}},
                       {"argument", {kI32x4, "%arg1"}}};
    auto entry = block(0, "entry");
    CfgInstruction call;
    call.opcode = "call";
    call.symbol = "vector_identity";
    call.result = "%called";
    call.resultValue = {kI32x4, "%called"};
    call.operands = {{kI32x4, "%arg1"}};
    entry->instructions.push_back(std::move(call));
    entry->instructions.push_back(binary(
        "add", {kI32x4, "%sum"}, {kI32x4, "%arg0"}, {kI32x4, "%called"}));
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = {kI32x4, "%sum"};
    function.blocks.push_back(std::move(entry));
    return function;
}

CfgFunction vectorSpillFunction() {
    CfgFunction function;
    function.name = "vector_spill";
    function.returnType = kI32x4;
    for (int index = 0; index < 20; ++index) {
        function.params.push_back(
            {"p" + std::to_string(index),
             {kI32x4, "%arg" + std::to_string(index)}});
    }
    auto entry = block(0, "entry");
    CfgValue accumulated{kI32x4, "%arg0"};
    for (int index = 1; index < 20; ++index) {
        CfgValue next{kI32x4, "%sum" + std::to_string(index)};
        entry->instructions.push_back(binary(
            "add", next, accumulated,
            {kI32x4, "%arg" + std::to_string(index)}));
        accumulated = std::move(next);
    }
    entry->terminator.kind = CfgTerminatorKind::Return;
    entry->terminator.returnValue = accumulated;
    function.blocks.push_back(std::move(entry));
    return function;
}

void testTypeModel() {
    const mc::Type i32x4 = mc::Type::fixedVector(mc::ScalarKind::Int, 4);
    const mc::Type f32x4 = mc::Type::fixedVector(mc::ScalarKind::Float, 4);
    require(i32x4.isVector(), "i32x4 should be a vector");
    require(!i32x4.isScalar(), "a vector must not satisfy scalar predicates");
    require(i32x4.str() == kI32x4, "debug vector spelling changed");
    require(i32x4.vectorElement().isNumeric(), "vector element should be scalar numeric");
    require(mc::cfg_detail::llvmValueType(i32x4) == kI32x4,
            "i32 vector CFG spelling changed");
    require(mc::cfg_detail::llvmValueType(f32x4) == kF32x4,
            "float vector CFG spelling changed");
#if MC_FINAL_VEC_IMPLICIT_CONVERSIONS
    require(mc::commonNumericType(i32x4, f32x4) == f32x4,
            "mixed numeric vectors should use scalar element promotion");
    require(mc::canAssign(i32x4, f32x4) && mc::canAssign(f32x4, i32x4),
            "equal-width numeric vectors should be implicitly convertible");
#else
    require(!mc::commonNumericType(i32x4, f32x4).isValid(),
            "disabled vector promotions must remain conservative");
    require(!mc::canAssign(i32x4, f32x4),
            "disabled vector conversions must remain conservative");
#endif
    require(!mc::canAssign(i32x4, mc::Type::fixedVector(mc::ScalarKind::Int, 2)),
            "different lane counts must not be assignable");
    require(!mc::Type::fixedVector(mc::ScalarKind::Int64, 2).isValid(),
            "unimplemented vector element widths must be rejected");
}

}  // namespace

int main(int argc, char** argv) {
    testTypeModel();

    CfgModule cfg;
    cfg.sourcePath = "<fixed-vector-test>";
    cfg.functions.push_back(vectorAddFunction());
    cfg.functions.push_back(vectorAdd64Function());
    cfg.functions.push_back(vectorFloatFunction());
    cfg.functions.push_back(vectorMemoryFunction());
    cfg.functions.push_back(vectorArrayFunction());
    cfg.functions.push_back(vectorPhiFunction());
    cfg.functions.push_back(vectorIdentityFunction());
    cfg.functions.push_back(vectorCallerFunction());
    cfg.functions.push_back(vectorLiveAcrossCallFunction());
    cfg.functions.push_back(vectorSpillFunction());

    mc::MachineModule machine =
        mc::selectAArch64Instructions(cfg, mc::AArch64Target::CortexA53Linux);
    mc::allocateAArch64Registers(machine);

    const mc::MachineFunction& liveAcrossCall =
        machine.functions[machine.functions.size() - 2];
    require(std::any_of(liveAcrossCall.allocation.begin(),
                        liveAcrossCall.allocation.end(),
                        [](const mc::MachineRegisterLocation& location) {
                            return location.spilled;
                        }),
            "128-bit vector live across a call was not protected");

    const mc::MachineFunction& spill = machine.functions.back();
    bool hasVectorSpill = false;
    for (std::size_t value = 0; value < spill.allocation.size(); ++value) {
        if (!spill.allocation[value].spilled) continue;
        if (spill.virtualRegisters[value] != mc::MachineValueClass::Vec128) continue;
        hasVectorSpill = true;
        const int slot = spill.allocation[value].spillSlot;
        require(slot >= 0, "spilled vector has no frame slot");
        require(spill.spillOffsets[static_cast<std::size_t>(slot)] % 16 == 0,
                "128-bit vector spill is not 16-byte aligned");
    }
    require(hasVectorSpill, "pressure test did not exercise vector spilling");

    std::ostringstream assembly;
    mc::writeAArch64Assembly(assembly, machine);
    const std::string text = assembly.str();
    require(text.find("add v") != std::string::npos &&
                text.find(".4s") != std::string::npos,
            "integer vector add was not emitted");
    require(text.find(".2s") != std::string::npos,
            "64-bit integer vector add was not emitted");
    require(text.find("fadd v") != std::string::npos,
            "floating vector add was not emitted");
    require(text.find("str q") != std::string::npos &&
                text.find("ldr q") != std::string::npos,
            "128-bit vector memory operations were not emitted");
    require(text.find("sxtw #4") != std::string::npos,
            "vector-array index did not use the 16-byte element stride");
    require(text.find("mov v") != std::string::npos &&
                text.find(".16b") != std::string::npos,
            "vector copy/phi lowering was not emitted");
    require(text.find("bl vector_identity") != std::string::npos,
            "vector call ABI path was not emitted");

    mc::MachineModule apple =
        mc::selectAArch64Instructions(cfg, mc::AArch64Target::AppleSilicon);
    mc::allocateAArch64Registers(apple);
    std::ostringstream appleAssembly;
    mc::writeAArch64Assembly(appleAssembly, apple);
    require(appleAssembly.str().find(".globl _vector_add_i32") !=
                std::string::npos,
            "Apple fixed-vector symbol emission was not exercised");
    require(appleAssembly.str().find("fadd v") != std::string::npos,
            "Apple fixed-vector arithmetic was not emitted");

    if (argc >= 2) {
        std::ofstream output(argv[1]);
        require(static_cast<bool>(output), "cannot open requested assembly output");
        output << text;
    }
    if (argc >= 3) {
        std::ofstream output(argv[2]);
        require(static_cast<bool>(output), "cannot open requested Apple assembly output");
        output << appleAssembly.str();
    }
    return 0;
}
